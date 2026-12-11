// Copyright (c) 2020 Ivan K.
// Copyright (c) 2020 The BCNode developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include "xpm.h"
#include "BTC/policy.h"
#include "BTC/scriptVerify.h"
#include "common/serializeUtils.h"

namespace XPM {
namespace Common {

bool setupChainParams(ChainParams *params, const char *network)
{
  if (strcmp(network, "main") == 0) {
    // Setup for mainnet
    params->networkId = NetworkIdMain;
    params->magic = 0xE7E5E7E4;
    params->DefaultPort = 9911;
    params->DefaultRPCPort = 9912;

    params->PublicKeyPrefix = {23};
    params->ScriptPrefix = {83};

    // As Primecoin: the height is in the coinbase from genesis on, OP_0..OP_16 below 17
    params->BIP34Height = 0;

    {
      // Genesis block
      // TODO: build it correct way
      params->GenesisBlock.Header.Version = 2;
      params->GenesisBlock.Header.HashPrevBlock.setNull();
      params->GenesisBlock.Header.Time = 1373064429;
      params->GenesisBlock.Header.Bits = 0x06000000;
      params->GenesisBlock.Header.Nonce = 383;
#ifdef _MSC_VER
      // MPIR supports 64-bit integer operands
      params->GenesisBlock.Header.PrimeChainMultiplier = ((uint64_t) 532541) * (uint64_t)(2 * 3 * 5 * 7 * 11 * 13 * 17 * 19 * 23);
#else
      static_assert(sizeof(long) == 8 && "4-byte long not supported");
      params->GenesisBlock.Header.PrimeChainMultiplier = ((unsigned long) 532541) * (unsigned long)(2 * 3 * 5 * 7 * 11 * 13 * 17 * 19 * 23);
#endif

      XPM::Proto::CTransaction tx;
      tx.Version = 1;
      tx.LockTime = 0;
      tx.TxIn.resize(1);
      tx.TxOut.resize(1);
      tx.TxIn[0].Sequence = -1;
      tx.TxIn[0].PreviousOutputHash.setNull();
      tx.TxIn[0].PreviousOutputIndex = -1;
      xmstream scriptSig;
      serialize(scriptSig, static_cast<uint8_t>(0));
      XPM::serialize(scriptSig, mpz_class(999));
      serialize(scriptSig, static_cast<uint8_t>(0x4C)); // OP_PUSHDATA1
      serialize(scriptSig, std::string("Sunny King - dedicated to Satoshi Nakamoto and all who have fought for the freedom of mankind"));
      xvectorFromStream(std::move(scriptSig), tx.TxIn[0].ScriptSig);
      tx.TxOut[0].Value = 100000000;
      params->GenesisBlock.Vtx.emplace_back(std::move(tx));
      params->GenesisBlock.Header.HashMerkleRoot = BTC::calculateBlockMerkleRoot(params->GenesisBlock);
      genesis_block_hash_assert_eq<XPM::X>(params->GenesisBlock.Header, "963d17ba4dc753138078a2f56afb3af9674e2546822badff26837db9a0152106");
    }

    params->minimalChainLength = 6;

    // DNS seeds
    params->DNSSeeds.assign({
      "seed.primecoin.info",
      "primeseed.muuttuja.org",
      "seed.primecoin.org",
      "xpm.dnsseed.coinsforall.io"
    });

  } else if (strcmp(network, "testnet") == 0) {
    // Setup for testnet
    params->networkId = NetworkIdTestnet;
    params->magic = 0xC3CBFEFB;
    params->DefaultPort = 9913;
    params->DefaultRPCPort = 9914;

    params->PublicKeyPrefix = {111};
    params->ScriptPrefix = {196};

    // As Primecoin: the height is in the coinbase from genesis on, OP_0..OP_16 below 17
    params->BIP34Height = 0;
    params->BIP66Height = 3058199;
    params->BIP65Height = 3058199;

    {
      // Genesis block
      // TODO: build it correct way
      params->GenesisBlock.Header.Version = 2;
      params->GenesisBlock.Header.HashPrevBlock.setNull();
      params->GenesisBlock.Header.Time = 1373063882;
      params->GenesisBlock.Header.Bits = 0x06000000;
      params->GenesisBlock.Header.Nonce = 1513;
#ifdef _MSC_VER
      params->GenesisBlock.Header.PrimeChainMultiplier = ((uint64_t) 585641) * (uint64_t)(2 * 3 * 5 * 7 * 11 * 13 * 17 * 19 * 23);
#else
      static_assert(sizeof(long) == 8 && "4-byte long not supported");
      params->GenesisBlock.Header.PrimeChainMultiplier = ((unsigned long) 585641) * (unsigned long)(2 * 3 * 5 * 7 * 11 * 13 * 17 * 19 * 23);
#endif

      XPM::Proto::CTransaction tx;
      tx.Version = 1;
      tx.LockTime = 0;
      tx.TxIn.resize(1);
      tx.TxOut.resize(1);
      xmstream scriptSig;
      tx.TxIn[0].Sequence = -1;
      tx.TxIn[0].PreviousOutputHash.setNull();
      tx.TxIn[0].PreviousOutputIndex = -1;
      serialize(scriptSig, static_cast<uint8_t>(0));
      XPM::serialize(scriptSig, mpz_class(999));
      serialize(scriptSig, static_cast<uint8_t>(0x4C)); // OP_PUSHDATA1
      serialize(scriptSig, std::string("Sunny King - dedicated to Satoshi Nakamoto and all who have fought for the freedom of mankind"));
      xvectorFromStream(std::move(scriptSig), tx.TxIn[0].ScriptSig);
      tx.TxOut[0].Value = 100000000;
      params->GenesisBlock.Vtx.emplace_back(std::move(tx));
      params->GenesisBlock.Header.HashMerkleRoot = BTC::calculateBlockMerkleRoot(params->GenesisBlock);
      genesis_block_hash_assert_eq<XPM::X>(params->GenesisBlock.Header, "221156cf301bc3585e72de34fe1efdb6fbd703bc27cfc468faa1cdd889d0efa0");
    }

    params->minimalChainLength = 2;

    // DNS seeds
    params->DNSSeeds.assign({
      "testseed.primecoin.info",
      "primeseedtn.muuttuja.org",
      "seed.testnet.primecoin.org",
      "xpmtestnet.dnsseed.coinsforall.io"
    });
  } else {
    return false;
  }

  return true;
}

// Header.Bits is a fixed point number xxxxxxxx.yyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyy where is
//   y: fractional part (low 24 bit), minimal unit is 0.000000059604644775390625
//   x: rational part (high 8 bit)

// Initialization
void initialize()
{
}

// XPM Proof of work
static constexpr int nFractionalBits = 24;
static constexpr unsigned TARGET_FRACTIONAL_MASK = (1u<<nFractionalBits) - 1;
static constexpr unsigned TARGET_LENGTH_MASK = ~TARGET_FRACTIONAL_MASK;
static constexpr uint64_t nFractionalDifficultyMax = (1llu << (nFractionalBits + 32));
static constexpr uint64_t nFractionalDifficultyMin = (1llu << 32);
static constexpr unsigned nWorkTransitionRatio = 32;

static inline unsigned int TargetGetLength(unsigned int nBits)
{
  return ((nBits & TARGET_LENGTH_MASK) >> nFractionalBits);
}

static inline unsigned int TargetGetFractional(unsigned int nBits)
{
    return (nBits & TARGET_FRACTIONAL_MASK);
}

/// Returns value of hyperbolic function of difficulty fractional part
/// range:
///   f(0.000000000000000000000000) = 2^32 = 4294967296
///   f(0.999999940395355224609375) = 2^56 = 72057594037927936
uint64_t TargetGetFractionalDifficulty(unsigned int nBits)
{
  return nFractionalDifficultyMax / static_cast<uint64_t>((1llu << nFractionalBits) - TargetGetFractional(nBits));
}

/// 6.000 256
/// 6.100 283
/// 6.500 496
/// 6.990 6253
/// 6.999 7945
/// 7.000 8192
/// 7.500 15887
/// 7.999 254261
/// 8.000 262144
UInt<256> GetBlockProof(const XPM::Proto::CBlockHeader &header, const XPM::Common::ChainParams &chainParams)
{
  BaseBlob<256> result;
  uint64_t nFractionalDifficulty = TargetGetFractionalDifficulty(header.Bits);
  mpz_class bnWork = 256;

  for (unsigned int nCount = chainParams.minimalChainLength; nCount < TargetGetLength(header.Bits); nCount++)
      bnWork *= nWorkTransitionRatio;

  // TODO: don't use bignum here
  // arith_uint256 can support multiplication and division too
#ifdef _MSC_VER
  // MPIR supports 64-bit operands
  bnWork *= ((uint64_t) nWorkTransitionRatio) * nFractionalDifficulty;
  bnWork /= (((uint64_t) nWorkTransitionRatio - 1) * nFractionalDifficultyMin + nFractionalDifficulty);
#else
  bnWork *= ((unsigned long) nWorkTransitionRatio) * (unsigned long)nFractionalDifficulty;
  bnWork /= (((unsigned long) nWorkTransitionRatio - 1) * (unsigned long)nFractionalDifficultyMin + (unsigned long)nFractionalDifficulty);
#endif

  return mpzToUint<256>(bnWork);
}


double hashrateScale(const XPM::Common::ChainParams &chainParams)
{
  // The work of a block that asks for a chain of exactly that length
  XPM::Proto::CBlockHeader header;
  header.Bits = HashrateChainLength << nFractionalBits;
  return 86400.0 / GetBlockProof(header, chainParams).getDouble();
}

static inline unsigned int TargetFromInt(unsigned int nLength)
{
    return (nLength << nFractionalBits);
}

static uint32_t fractionalPart( XPM::Common::CheckConsensusCtx &ctx)
{
  // Calculate fractional length
  // ctx.exp = ((ctx.bn - ctx.result) << nFractionalBits) / ctx.bn
  mpz_sub(ctx.exp, ctx.bn, ctx.FermatResult);
  mpz_mul_2exp(ctx.exp, ctx.exp, nFractionalBits);
  mpz_div(ctx.exp, ctx.exp, ctx.bn);
  return static_cast<uint32_t>(mpz_get_ui(ctx.exp)) & ((1 << nFractionalBits) - 1);
}

static bool FermatProbablePrimalityTest(XPM::Common::CheckConsensusCtx &ctx)
{
  // FermatResult = 2^(bn - 1) mod bn
  mpz_sub_ui(ctx.exp, ctx.bn, 1);
  mpz_powm(ctx.FermatResult, ctx.two, ctx.exp, ctx.bn);
  return mpz_cmp_ui(ctx.FermatResult, 1) == 0;
}

static bool EulerLagrangeLifchitzPrimalityTest(XPM::Common::CheckConsensusCtx &ctx, bool isSophieGermain)
{
  // EulerResult = 2^((bn - 1)/2) mod bn
  mpz_sub_ui(ctx.exp, ctx.bn, 1);
  mpz_fdiv_q_2exp(ctx.exp, ctx.exp, 1);
  mpz_powm(ctx.EulerResult, ctx.two, ctx.exp, ctx.bn);

  // FermatResult = (EulerResult ^ 2) mod bn = 2^(bn - 1) mod bn
  mpz_mul(ctx.FermatResult, ctx.EulerResult, ctx.EulerResult);
  mpz_mod(ctx.FermatResult, ctx.FermatResult, ctx.bn);

  auto mod8 = mpz_get_ui(ctx.bn) % 8;
  bool passedTest = false;
  if (isSophieGermain && (mod8 == 7)) {
    passedTest = mpz_cmp_ui(ctx.EulerResult, 1) == 0;
  } else if (isSophieGermain && (mod8 == 3)) {
    mpz_add_ui(ctx.exp, ctx.EulerResult, 1);
    passedTest = mpz_cmp(ctx.exp, ctx.bn) == 0;
  } else if ((!isSophieGermain) && (mod8 == 5)) {
    mpz_add_ui(ctx.exp, ctx.EulerResult, 1);
    passedTest = mpz_cmp(ctx.exp, ctx.bn) == 0;
  } else if ((!isSophieGermain) && (mod8 == 1)) {
    passedTest = mpz_cmp_ui(ctx.EulerResult, 1) == 0;
  }

  return passedTest;
}

static unsigned primeChainLength(XPM::Common::CheckConsensusCtx &ctx, bool isSophieGermain)
{
  if (!FermatProbablePrimalityTest(ctx))
    return fractionalPart(ctx);

  uint32_t rationalPart = 0;
  while (true) {
    rationalPart++;

    // Calculate next number in Cunningham chain
    // 1CC (Sophie Germain) bn = bn*2 + 1
    // 2CC bn = bn*2 - 1
    mpz_mul_2exp(ctx.bn, ctx.bn, 1);
    if (isSophieGermain)
      mpz_add_ui(ctx.bn, ctx.bn, 1);
    else
      mpz_sub_ui(ctx.bn, ctx.bn, 1);

    bool EulerTestPassed = EulerLagrangeLifchitzPrimalityTest(ctx, isSophieGermain);
    bool FermatTestPassed = mpz_cmp_ui(ctx.FermatResult, 1) == 0;
    if (EulerTestPassed != FermatTestPassed) {
      // Euler-Lagrange-Lifchitz and Fermat tests gives different results!
      return 0;
    }

    if (!EulerTestPassed)
      return (rationalPart << nFractionalBits) | fractionalPart(ctx);
  }
}

/// Get length of chain type 1 / Sophie Germain (n, 2n+1, ...)
static inline uint32_t c1Length(XPM::Common::CheckConsensusCtx &ctx)
{
  mpz_sub_ui(ctx.bn, ctx.bnPrimeChainOrigin, 1);
  return primeChainLength(ctx, true);
}

/// Get length of chain type 2 (n, 2n-1, ...)
static inline uint32_t c2Length(XPM::Common::CheckConsensusCtx &ctx)
{
  mpz_add_ui(ctx.bn, ctx.bnPrimeChainOrigin, 1);
  return primeChainLength(ctx, false);
}

/// Get length of bitwin chain
static inline uint32_t bitwinLength(uint32_t l1, uint32_t l2)
{
  return TargetGetLength(l1) > TargetGetLength(l2) ?
    (l2 + TargetFromInt(TargetGetLength(l2)+1)) :
    (l1 + TargetFromInt(TargetGetLength(l1)));
}

void checkConsensusInitialize(CheckConsensusCtx &ctx)
{
  mpz_init(ctx.bnPrimeChainOrigin);
  mpz_init(ctx.bn);
  mpz_init(ctx.exp);
  mpz_init(ctx.EulerResult);
  mpz_init(ctx.FermatResult);
  mpz_init(ctx.two);
  mpz_set_ui(ctx.two, 2);
}

bool checkConsensus(const Proto::CBlockHeader &header, XPM::Common::CheckConsensusCtx &ctx, BC::Common::ChainParams &chainParams)
{
  // Check target
  if (TargetGetLength(header.Bits) < chainParams.minimalChainLength || TargetGetLength(header.Bits) > 99)
    return false;

  UInt<256> hash = header.GetOriginalHeaderHash();

  // Check header hash limit (most significant bit of hash must be 1)
  if (!(hash.data()[3] & 0x8000000000000000ULL))
    return false;

  {

  }

  // Check target for prime proof-of-work
  uintToMpz(ctx.bnPrimeChainOrigin, hash);
  // ctx.bnPrimeChainOrigin = uintToMpz(hash);

  // uint256ToBN(ctx.bnPrimeChainOrigin, hash);
  mpz_mul(ctx.bnPrimeChainOrigin, ctx.bnPrimeChainOrigin, header.PrimeChainMultiplier.get_mpz_t());

  auto bnPrimeChainOriginBitSize = mpz_sizeinbase(ctx.bnPrimeChainOrigin, 2);
  if (bnPrimeChainOriginBitSize < 255)
    return false;
  if (bnPrimeChainOriginBitSize > 2000)
    return false;

  uint32_t l1 = c1Length(ctx);
  uint32_t l2 = c2Length(ctx);
  uint32_t lbitwin = bitwinLength(l1, l2);
  if (!(l1 >= header.Bits || l2 >= header.Bits || lbitwin >= header.Bits))
    return false;

  uint32_t chainLength;
  chainLength = std::max(l1, l2);
  chainLength = std::max(chainLength, lbitwin);

  // Check that the certificate (PrimeChainMultiplier) is normalized
  if (mpz_get_ui(header.PrimeChainMultiplier.get_mpz_t()) % 2 == 0 && mpz_get_ui(ctx.bnPrimeChainOrigin) % 4 == 0) {
     mpz_fdiv_q_2exp(ctx.bnPrimeChainOrigin, ctx.bnPrimeChainOrigin, 1);

     // Calculate extended C1, C2 & bitwin chain lengths
     mpz_sub_ui(ctx.bn, ctx.bnPrimeChainOrigin, 1);
     uint32_t l1Extended = FermatProbablePrimalityTest(ctx) ? l1 + (1 << nFractionalBits) : fractionalPart(ctx);
     mpz_add_ui(ctx.bn, ctx.bnPrimeChainOrigin, 1);
     uint32_t l2Extended = FermatProbablePrimalityTest(ctx) ? l2 + (1 << nFractionalBits) : fractionalPart(ctx);
     uint32_t lbitwinExtended = bitwinLength(l1Extended, l2Extended);
     if (l1Extended > chainLength || l2Extended > chainLength || lbitwinExtended > chainLength)
       return false;
  }

  // TODO: store chain length and type (for what?)
  return true;
}

bool checkBlockStandalone(const XPM::Proto::CBlock &block,
                          XPM::Proto::CBlockValidationData &validation,
                          const XPM::Common::ChainParams &chainParams,
                          std::string &error)
{
  bool isValid = true;

  // Block validation
  isValid &= BTC::validateBlockSize(block, XPM::Configuration::MaxBlockSize, error);
  isValid &= BTC::validateMerkleRoot(block, validation.TxIds, error);
  isValid &= BTC::validateBlockCoinbase(block, error);
  isValid &= BTC::validateBlockSigOps(block, XPM::Configuration::MaxBlockSigOps, error);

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
  return isValid;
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
  isValid &= BTC::validateTxFinal(block.Vtx[0], index.Height, context.BlockTime, error);
  isValid &= BTC::validateBlockTransactions(block, linkedOutputs, XPM::Configuration::MaxMoney, checkTx, fees, error);
  isValid &= BTC::validateCoinbaseAmount(block, XPM::Configuration::Subsidy::of(index, chainParams), fees, error);
  return isValid;
}

bool checkTransactionStandalone(const Proto::CTransaction &tx, const ChainParams&, std::string &error)
{
  bool isValid = true;
  isValid &= BTC::validateTxNotEmpty(tx, error);
  isValid &= BTC::validateTxSize(BTC::Io<Proto::CTransaction>::getSerializedSize(tx, false), XPM::Configuration::MaxBlockSize, error);
  isValid &= BTC::validateTxOutputValues(tx, XPM::Configuration::MaxMoney, error);
  isValid &= BTC::validateTxOutputMinimum(tx, XPM::Configuration::MinTxOutAmount, error);
  isValid &= BTC::validateTxPrevoutNull(tx, error);
  isValid &= BTC::validateTxDuplicateInputs(tx, error);
  return isValid;
}

// CSV never activated: locktime counts against the block's own time, BIP68 and BIP113 are policy

bool checkTransactionChainstate(const Proto::CTransaction &tx,
                                const BTC::CPrevout *prevouts,
                                const BTC::CTxContext &context,
                                const ChainParams &chainParams,
                                int64_t &fee,
                                std::string &error)
{
  auto maturity = [&chainParams](uint32_t height) { return coinbaseMaturity(chainParams, height); };
  bool isValid = true;
  isValid &= BTC::validateTxInputValues(tx, prevouts, XPM::Configuration::MaxMoney, fee, error);
  isValid &= BTC::validateTxCoinbaseMaturity(tx, prevouts, context.Height, maturity, error);
  isValid &= BTC::validateTxFinal(tx, context.Height, context.BlockTime, error);
  return isValid;
}

bool checkPolicyStandalone(const Proto::CTransaction &tx, const BTC::CTxCost &cost, std::string &error)
{
  bool isValid = true;
  isValid &= BTC::validateStandardVersion(tx, XPM::Configuration::MaxStandardTxVersion, error);
  isValid &= BTC::validateStandardWeight(cost, error);
  isValid &= BTC::validateStandardScriptSigs(tx, XPM::Configuration::MaxStandardScriptSigSize, error);
  isValid &= BTC::validateStandardOutputs(tx, XPM::Configuration::MaxOpReturnRelay, XPM::Configuration::HasWitness, error);
  isValid &= BTC::validateSingleDataOutput(tx, error);
  isValid &= BTC::validateNoDust(tx, XPM::Configuration::DustRelayTxFee, XPM::Configuration::FeeRoundsUp, error);
  isValid &= BTC::validateNonWitnessSize(cost, XPM::Configuration::MinStandardTxNonWitnessSize, error);
  return isValid;
}

// A witness byte weighs one: no transaction is longer than its weight
size_t maxStandardTxSize()
{
  return BTC::Policy::MaxStandardTxWeight;
}

uint32_t blockScriptFlags(const BlockIndex &index, const ChainParams &chainParams)
{
  uint32_t flags = BTC::EScriptP2SH;
  if (index.Height >= chainParams.BIP66Height)
    flags |= BTC::EScriptDerSig;
  if (index.Height >= chainParams.BIP65Height)
    flags |= BTC::EScriptCheckLockTimeVerify;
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

BTC::EScriptRefusal checkPolicyScripts(const Proto::CTransaction &tx,
                                       std::span<const Script::CUnspentOutputInfo* const> spent,
                                       std::string &error,
                                       BTC::CScriptCount &count)
{
  return BTC::verifyTransactionPolicy(tx, spent, XPM::Configuration::StandardScriptFlags, XPM::Configuration::MandatoryScriptFlags, error, count);
}

// Core's STANDARD_LOCKTIME_VERIFY_FLAGS: BIP68 and BIP113 of the mempool only

bool checkPolicyContextual(const Proto::CTransaction &tx,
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
  isValid &= BTC::validateMinRelayFee(fee, cost, XPM::Configuration::MinRelayTxFee, XPM::Configuration::FeeRoundsUp, error);
  return isValid;
}

}

// Primecoin Core's TargetGetMint: 999 coins over the square of the chain length the bits ask for,
// rounded down to the cent; none for bits no valid block has
int64_t CSubsidy::of(const Common::BlockIndex &index, const Common::ChainParams &chainParams)
{
  if (!index.Height)
    return BTC::genesisCoinbaseValue(chainParams);
  constexpr uint64_t MintLimit = 999 * 100000000ull;
  constexpr uint64_t Cent = 1000000;
  const uint32_t bits = index.Header.Bits;
  if (Common::TargetGetLength(bits) < chainParams.minimalChainLength)
    return 0;
  uint64_t mint = (MintLimit << Common::nFractionalBits) / bits;
  mint = (mint << Common::nFractionalBits) / bits;
  mint = mint / Cent * Cent;
  return mint > MintLimit ? 0 : static_cast<int64_t>(mint);
}
}
