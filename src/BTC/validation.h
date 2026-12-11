#pragma once

#include "proto.h"
#include "script.h"
#include "merkleTree.h"
#include "common/blockFacts.h"
#include "db/coinWord.h"
#include "common/scriptCheck.h"
#include "common/serializeUtils.h"
#include <algorithm>
#include <cassert>
#include <cstring>
#include <functional>
#include <limits>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace BTC {

// The subsidy of a schedule that starts at `initial` and halves every `interval` blocks; none once
// the shift would go past the 64 bits (Core's GetBlockSubsidy)
static inline int64_t halvingSubsidy(uint32_t height, uint32_t interval, int64_t initial)
{
  const uint32_t halvings = height / interval;
  return halvings >= 64 ? 0 : initial >> halvings;
}

// What the genesis block pays: no node checks its subsidy, the coinbase is all there is
template<typename Params> int64_t genesisCoinbaseValue(const Params &chainParams)
{
  int64_t value = 0;
  if (!chainParams.GenesisBlock.Vtx.empty()) {
    for (const auto &txOut: chainParams.GenesisBlock.Vtx[0].TxOut)
      value += txOut.Value;
  }
  return value;
}

// The facts of a block on Bitcoin's money rules, every spent coin linked. The connect has checked
// the money already (checkBlockChainstate): nothing here refuses
template<typename Config>
struct CBlockFactsTy {
  template<typename BlockTy, typename ValidationTy, typename LinkedTy>
  static CBlockFacts of(const BlockTy &block, const ValidationTy &validation, const LinkedTy &linkedOutputs) {
    CBlockFacts facts;
    facts.Transactions = static_cast<uint32_t>(block.Vtx.size());
    for (size_t i = 0; i < block.Vtx.size(); i++) {
      const auto &tx = block.Vtx[i];
      const bool coinbase = i == 0;
      // A coinbase repeat (BIP30) overwrites the coins of its twin: one of the two pays nothing
      const bool replaces = coinbase && validation.CoinbaseRepeat;
      int64_t valueOut = 0;
      for (const auto &out: tx.TxOut) {
        valueOut += out.Value;
        if (replaces || Script::classify(out.PkScript.data(), out.PkScript.size()) == Script::CUnspentOutputInfo::EOpReturn)
          facts.Burned += out.Value;
        else
          facts.Coins++;
      }
      facts.Outputs += static_cast<uint32_t>(tx.TxOut.size());
      if (coinbase) {
        facts.Reward = valueOut;
        continue;
      }

      const auto &linkedTx = linkedOutputs.Tx[i].TxIn;
      int64_t valueIn = 0;
      for (size_t j = 0; j < tx.TxIn.size(); j++)
        valueIn += reinterpret_cast<const Script::CUnspentOutputInfo*>(linkedTx[j].data())->Value;
      facts.Inputs += static_cast<uint32_t>(tx.TxIn.size());
      facts.Fees += valueIn - valueOut;
    }
    return facts;
  }

  // A genesis block the coin does not connect (ChainParams::ConnectGenesis): its coinbase, alone in
  // it, pays coins that never circulate
  template<typename ParamsTy> static CBlockFacts genesis(const ParamsTy &chainParams) {
    CBlockFacts facts;
    if (chainParams.GenesisBlock.Vtx.empty())
      return facts;
    facts.Transactions = 1;
    facts.Outputs = static_cast<uint32_t>(chainParams.GenesisBlock.Vtx[0].TxOut.size());
    facts.Reward = genesisCoinbaseValue(chainParams);
    facts.Burned = facts.Reward;
    return facts;
  }

  // The facts follow from the transactions, which the merkle root names: its first bytes tell a
  // block from the one a reorganization put at its height
  template<typename HeaderTy> static uint64_t id(const HeaderTy &header) {
    uint64_t id;
    memcpy(&id, header.HashMerkleRoot.begin(), sizeof(id));
    return id;
  }
};

template<typename BlockTy>
void validationDataInitialize(const BlockTy &block, BTC::Proto::CBlockValidationData &validation)
{
  // Core's HasWitness of any transaction; a segwit block answers at its coinbase input
  validation.HasWitnessData = std::any_of(block.Vtx.begin(), block.Vtx.end(), [](const auto &tx) {
    return std::any_of(tx.TxIn.begin(), tx.TxIn.end(), [](const auto &in) { return !in.WitnessStack.empty(); });
  });
  validation.TxIds.resize(block.Vtx.size());
  // Calculate the txid of every transaction
  for (size_t i = 0; i < block.Vtx.size(); i++)
    validation.TxIds[i] = block.Vtx[i].getTxId();
  // Retrieve the offset and size of every transaction
  BTC::fillTxLayout(block, validation.TxLayout);
}


// The limit applies to the base size, hence the context dropping the witness data; a coin
// whose blocks carry more passes its own, as LTC does to keep the extension block out of the
// count the way Core's SERIALIZE_NO_MWEB does
template<typename BlockTy, typename CtxTy = bool>
bool validateBlockSize(const BlockTy &block, size_t limit, std::string &error, CtxTy ctx = false)
{
  bool result = BTC::Io<BlockTy>::getSerializedSize(block, ctx) <= limit;
  if (!result)
    error = "bad-blocksize";
  return result;
}

// Over the txids precomputed by validationDataInitialize - checking them against the header makes
// them trustworthy for every later consumer. calculateMerkleRoot folds the array in place, hence the copy
template<typename BlockTy>
bool validateMerkleRoot(const BlockTy &block, const xvector<Proto::TxHashTy> &txIds, std::string &error) {
  assert(txIds.size() == block.Vtx.size());
  std::unique_ptr<BaseBlob<256>[]> hashes(new BaseBlob<256>[txIds.size()]);
  std::copy(txIds.begin(), txIds.end(), hashes.get());
  bool result = calculateMerkleRoot(hashes.get(), txIds.size()) == block.Header.HashMerkleRoot;
  if (!result)
    error = "bad-merkleroot";
  return result;
}

template<typename BlockTy>
bool validateWitnessCommitment(const BlockTy &block, const xvector<Proto::TxHashTy> &txIds, bool hasWitnessData, std::string &error) {
  if (block.Vtx.empty() || block.Vtx[0].TxIn.empty()) {
    error = "bad-coinbase-missing";
    return false;
  }
  const auto &coinbaseTxIn = block.Vtx[0].TxIn[0];

  // Get commitment txout index
  size_t commitmentPos = std::numeric_limits<size_t>::max();
  for (size_t i = 0, ie = block.Vtx[0].TxOut.size(); i != ie; ++i) {
    const xvector<uint8_t> &pkScript = block.Vtx[0].TxOut[i].PkScript;
    if (pkScript.size() >= 38 &&
        pkScript[0] == BTC::Script::OP_RETURN &&
        pkScript[1] == 0x24 &&
        pkScript[2] == 0xaa &&
        pkScript[3] == 0x21 &&
        pkScript[4] == 0xa9 &&
        pkScript[5] == 0xed) {
      // Store last found witness commitment index
      commitmentPos = i;
    }
  }

  if (commitmentPos == std::numeric_limits<size_t>::max()) {
    if (hasWitnessData) {
      error = "witness-data-without-commitment";
      return false;
    }
    return true;
  }

  const uint8_t *commitmentData = block.Vtx[0].TxOut[commitmentPos].PkScript.data();

  // Check witness nonce
  if (coinbaseTxIn.WitnessStack.size() != 1 || coinbaseTxIn.WitnessStack[0].size() != 32) {
    // Miners embedded the commitment output before segwit activation, in
    // blocks with no witness data at all; Core checks it only after activation.
    // Height-free equivalent: skip the check when nothing carries witness data
    if (!hasWitnessData)
      return true;

    error = "bad-witness-nonce";
    return false;
  }
  const uint8_t *witnessNonce = coinbaseTxIn.WitnessStack[0].data();

  // Calculate witness merkle root
  BaseBlob<256> witnessMerkleRoot = calculateBlockWitnessMerkleRoot(block, txIds);
  // Calculate witness commitment
  BaseBlob<256> commitment = sha256d(witnessMerkleRoot.begin(), witnessMerkleRoot.size(), witnessNonce, 32);

  bool result = memcmp(commitment.begin(), commitmentData+6, 32) == 0;
  if (!result)
    error = "bad-witness-commitment";
  return result;
}

// Core's rule: the coinbase scriptSig starts with the bytes of CScript() << height - OP_1..OP_16 for the
// small heights, a direct push of the minimal CScriptNum otherwise. No other encoding of the height passes
template<typename BlockTy>
bool validateBIP34(uint32_t height, const BlockTy &block, uint32_t bip34Height, std::string &error) {
  if (height < bip34Height)
    return true;

  // The push length, four bytes of the height and a sign byte at most
  uint8_t expected[6];
  size_t size = 0;
  if (height == 0) {
    expected[size++] = Script::OP_0;
  } else if (height <= 16) {
    expected[size++] = static_cast<uint8_t>(Script::OP_1 + height - 1);
  } else {
    size = 1;
    for (uint32_t v = height; v; v >>= 8)
      expected[size++] = static_cast<uint8_t>(v);
    // The top bit of the last byte is the sign: a positive number that sets it takes one more byte
    if (expected[size - 1] & 0x80)
      expected[size++] = 0;
    expected[0] = static_cast<uint8_t>(size - 1);
  }

  if (block.Vtx.empty() || block.Vtx[0].TxIn.empty() ||
      block.Vtx[0].TxIn[0].ScriptSig.size() < size ||
      memcmp(block.Vtx[0].TxIn[0].ScriptSig.data(), expected, size) != 0) {
    error = "bad-cb-height";
    return false;
  }
  return true;
}

static inline bool validateUnexpectedWitness(uint32_t height, bool hasWitnessData, uint32_t segwitHeight, std::string &error) {
  bool result = !(height < segwitHeight && hasWitnessData);
  if (!result)
    error = "unexpected-witness-data";
  return result;
}

// Transactions: Core's CheckTransaction, CheckTxInputs, IsFinalTx and SequenceLocks, one rule to a
// function. Finding the outputs a transaction spends is the caller's business. Scripts and the
// coins' own parts (MWEB, the shielded pools) are not checked yet: taken as valid

// A spent output as the rules see it
struct CPrevout {
  int64_t Value = 0;
  // Script::CUnspentOutputInfo::EType: policy needs no more of the script than its form
  uint8_t Type = Script::CUnspentOutputInfo::ENonStandard;
  // The height of the block that created it
  uint32_t Height = 0;
  bool Coinbase = false;
  // MWEB: a peg-out, a HogEx output past the first
  bool Pegout = false;
  // Core's GetSigOpCount(true) of its script
  uint32_t SigOps = 0;
};

// The block a transaction is checked for
struct CTxContext {
  uint32_t Height = 0;
  // Its own time: locktime counts against it where BIP113 is not consensus. For the mempool, now
  int64_t BlockTime = 0;
  int64_t MedianTimePast = 0;
  // Of a block below on the same chain: BIP68 time locks count from it
  std::function<int64_t(uint32_t)> MedianTimePastAt;
};

// What the mempool policy measures (policy.h)
struct CTxCost;

// The mempool's script checks (scriptVerify.h): a coin's checkPolicyScripts takes these
struct CScriptCount;
enum class EScriptRefusal : uint8_t;

// Core's IsCoinBase: one input, the null prevout
template<typename TxTy>
bool isCoinbase(const TxTy &tx)
{
  return tx.TxIn.size() == 1 && tx.TxIn[0].PreviousOutputHash.isNull() && tx.TxIn[0].PreviousOutputIndex == 0xFFFFFFFF;
}

// The coinbase first, and only there
template<typename BlockTy>
bool validateBlockCoinbase(const BlockTy &block, std::string &error)
{
  if (block.Vtx.empty() || !isCoinbase(block.Vtx[0])) {
    error = "bad-cb-missing";
    return false;
  }
  for (size_t i = 1; i < block.Vtx.size(); i++) {
    if (isCoinbase(block.Vtx[i])) {
      error = "bad-cb-multiple";
      return false;
    }
  }
  return true;
}

// The legacy sigops of every script: Core's CheckBlock limit, before the inputs are known
template<typename BlockTy>
bool validateBlockSigOps(const BlockTy &block, unsigned limit, std::string &error)
{
  unsigned sigOps = 0;
  for (const auto &tx: block.Vtx) {
    for (const auto &in: tx.TxIn)
      sigOps += Script::sigOpCount(in.ScriptSig.data(), in.ScriptSig.data() + in.ScriptSig.size(), false);
    for (const auto &out: tx.TxOut)
      sigOps += Script::sigOpCount(out.PkScript.data(), out.PkScript.data() + out.PkScript.size(), false);
  }
  if (sigOps > limit) {
    error = "bad-blk-sigops";
    return false;
  }
  return true;
}

template<typename TxTy>
bool validateTxNotEmpty(const TxTy &tx, std::string &error)
{
  if (tx.TxIn.empty()) {
    error = "bad-txns-vin-empty";
    return false;
  }
  if (tx.TxOut.empty()) {
    error = "bad-txns-vout-empty";
    return false;
  }
  return true;
}

// Litecoin's: an MWEB-only transaction has both in its MWEB part
template<typename TxTy>
bool validateTxNotEmptyMweb(const TxTy &tx, std::string &error)
{
  if (tx.hasMweb() && tx.TxIn.empty() && tx.TxOut.empty())
    return true;
  return validateTxNotEmpty(tx, error);
}

// Zcash's: the shielded parts stand in for either side
template<typename TxTy>
bool validateTxNotEmptyShielded(const TxTy &tx, std::string &error)
{
  if (tx.TxIn.empty() && tx.JoinSplits.empty() && tx.ShieldedSpends.empty()) {
    error = "bad-txns-vin-empty";
    return false;
  }
  if (tx.TxOut.empty() && tx.JoinSplits.empty() && tx.ShieldedOutputs.empty()) {
    error = "bad-txns-vout-empty";
    return false;
  }
  return true;
}

// The transaction fits a block. The size is the coin's: without the witness (and MWEB for
// Litecoin) as Core counts it, the whole transaction for Zcash
static inline bool validateTxSize(size_t size, size_t limit, std::string &error)
{
  if (size > limit) {
    error = "bad-txns-oversize";
    return false;
  }
  return true;
}

template<typename TxTy>
bool validateTxOutputValues(const TxTy &tx, int64_t maxMoney, std::string &error)
{
  int64_t total = 0;
  for (const auto &out: tx.TxOut) {
    if (out.Value < 0) {
      error = "bad-txns-vout-negative";
      return false;
    }
    if (out.Value > maxMoney) {
      error = "bad-txns-vout-toolarge";
      return false;
    }
    total += out.Value;
    if (total > maxMoney) {
      error = "bad-txns-txouttotal-toolarge";
      return false;
    }
  }
  return true;
}

// Primecoin's: no output below the minimum
template<typename TxTy>
bool validateTxOutputMinimum(const TxTy &tx, int64_t minimum, std::string &error)
{
  for (const auto &out: tx.TxOut) {
    if (out.Value < minimum) {
      error = "bad-txns-vout-belowminimum";
      return false;
    }
  }
  return true;
}

// A coinbase carries a scriptSig of 2 to 100 bytes; any other transaction spends no null prevout
template<typename TxTy>
bool validateTxPrevoutNull(const TxTy &tx, std::string &error)
{
  auto isNull = [](const auto &in) { return in.PreviousOutputHash.isNull() && in.PreviousOutputIndex == 0xFFFFFFFF; };
  if (isCoinbase(tx)) {
    const size_t size = tx.TxIn[0].ScriptSig.size();
    if (size < 2 || size > 100) {
      error = "bad-cb-length";
      return false;
    }
    return true;
  }

  for (const auto &in: tx.TxIn) {
    if (isNull(in)) {
      error = "bad-txns-prevout-null";
      return false;
    }
  }
  return true;
}

template<typename TxTy>
bool validateTxDuplicateInputs(const TxTy &tx, std::string &error)
{
  std::vector<std::pair<Proto::TxHashTy, uint32_t>> outpoints;
  outpoints.reserve(tx.TxIn.size());
  for (const auto &in: tx.TxIn)
    outpoints.emplace_back(in.PreviousOutputHash, in.PreviousOutputIndex);
  std::sort(outpoints.begin(), outpoints.end(), [](const auto &l, const auto &r) {
    int c = memcmp(l.first.begin(), r.first.begin(), l.first.size());
    return c < 0 || (c == 0 && l.second < r.second);
  });

  if (std::adjacent_find(outpoints.begin(), outpoints.end()) != outpoints.end()) {
    error = "bad-txns-inputs-duplicate";
    return false;
  }
  return true;
}

// The outputs passed validateTxOutputValues. Sets the fee once the values pass
template<typename TxTy>
bool validateTxInputValues(const TxTy &tx, const CPrevout *prevouts, int64_t maxMoney, int64_t &fee, std::string &error)
{
  int64_t valueIn = 0;
  for (size_t i = 0; i < tx.TxIn.size(); i++) {
    if (prevouts[i].Value < 0 || prevouts[i].Value > maxMoney) {
      error = "bad-txns-inputvalues-outofrange";
      return false;
    }
    valueIn += prevouts[i].Value;
    if (valueIn > maxMoney) {
      error = "bad-txns-inputvalues-outofrange";
      return false;
    }
  }

  int64_t valueOut = 0;
  for (const auto &out: tx.TxOut)
    valueOut += out.Value;

  // Zcash: the shielded pools pay into the transparent one and take from it (zcashd's
  // GetShieldedValueIn and GetValueOut). The ranges keep the sums from overflowing; zcashd's own
  // checks of these amounts are not here yet
  if constexpr (requires { tx.JoinSplits; tx.ValueBalance; }) {
    if (tx.ValueBalance < -maxMoney || tx.ValueBalance > maxMoney) {
      error = "bad-txns-valuebalance-toolarge";
      return false;
    }
    int64_t shieldedIn = std::max<int64_t>(tx.ValueBalance, 0);
    int64_t shieldedOut = std::max<int64_t>(-tx.ValueBalance, 0);
    for (const auto &joinSplit: tx.JoinSplits) {
      if (joinSplit.VpubOld < 0 || joinSplit.VpubOld > maxMoney || joinSplit.VpubNew < 0 || joinSplit.VpubNew > maxMoney) {
        error = "bad-txns-vpub-outofrange";
        return false;
      }
      shieldedIn += joinSplit.VpubNew;
      shieldedOut += joinSplit.VpubOld;
      if (shieldedIn > maxMoney || shieldedOut > maxMoney) {
        error = "bad-txns-vpub-outofrange";
        return false;
      }
    }

    valueIn += shieldedIn;
    if (valueIn > maxMoney) {
      error = "bad-txns-inputvalues-outofrange";
      return false;
    }
    valueOut += shieldedOut;
    if (valueOut > maxMoney) {
      error = "bad-txns-txouttotal-toolarge";
      return false;
    }
  }

  if (valueIn < valueOut) {
    error = "bad-txns-in-belowout";
    return false;
  }

  fee = valueIn - valueOut;
  return true;
}

// maturity(height): the blocks a coinbase output created at that height waits
template<typename TxTy, typename MaturityTy>
bool validateTxCoinbaseMaturity(const TxTy &tx, const CPrevout *prevouts, uint32_t height, MaturityTy maturity, std::string &error)
{
  for (size_t i = 0; i < tx.TxIn.size(); i++) {
    if (prevouts[i].Coinbase && height - prevouts[i].Height < maturity(prevouts[i].Height)) {
      error = "bad-txns-premature-spend-of-coinbase";
      return false;
    }
  }
  return true;
}

template<typename TxTy>
bool validateTxPegoutMaturity(const TxTy &tx, const CPrevout *prevouts, uint32_t height, uint32_t maturity, std::string &error)
{
  for (size_t i = 0; i < tx.TxIn.size(); i++) {
    if (prevouts[i].Pegout && height - prevouts[i].Height < maturity) {
      error = "bad-txns-premature-spend-of-pegout";
      return false;
    }
  }
  return true;
}

// validateUnexpectedWitness for one transaction: no witness before segwit
template<typename TxTy>
bool validateTxUnexpectedWitness(const TxTy &tx, uint32_t height, uint32_t segwitHeight, std::string &error)
{
  const bool hasWitness = std::any_of(tx.TxIn.begin(), tx.TxIn.end(), [](const auto &in) { return !in.WitnessStack.empty(); });
  return validateUnexpectedWitness(height, hasWitness, segwitHeight, error);
}

// Locktime against the height and, past the threshold, a time: the block's own, or its median time
// past where BIP113 holds
template<typename TxTy>
bool validateTxFinal(const TxTy &tx, uint32_t height, int64_t time, std::string &error)
{
  constexpr int64_t LocktimeThreshold = 500000000;
  const int64_t lockTime = tx.LockTime;
  if (lockTime == 0 || lockTime < (lockTime < LocktimeThreshold ? static_cast<int64_t>(height) : time))
    return true;

  for (const auto &in: tx.TxIn) {
    if (in.Sequence != 0xFFFFFFFF) {
      error = "bad-txns-nonfinal";
      return false;
    }
  }
  return true;
}

// BIP68 relative locks, counted from the blocks that created the spent outputs
template<typename TxTy>
bool validateTxSequenceLocks(const TxTy &tx, const CPrevout *prevouts, const CTxContext &context, std::string &error)
{
  constexpr uint32_t DisableFlag = 1u << 31;
  constexpr uint32_t TypeFlag = 1u << 22;
  constexpr uint32_t Mask = 0x0000FFFF;
  constexpr int Granularity = 9;

  // Version as unsigned, as Core compares it
  if (static_cast<uint32_t>(tx.Version) < 2)
    return true;

  int64_t minHeight = -1;
  int64_t minTime = -1;
  for (size_t i = 0; i < tx.TxIn.size(); i++) {
    const uint32_t sequence = tx.TxIn[i].Sequence;
    if (sequence & DisableFlag)
      continue;
    const int64_t coinHeight = prevouts[i].Height;
    if (sequence & TypeFlag) {
      int64_t coinTime = context.MedianTimePastAt(static_cast<uint32_t>(std::max<int64_t>(coinHeight - 1, 0)));
      minTime = std::max(minTime, coinTime + (static_cast<int64_t>(sequence & Mask) << Granularity) - 1);
    } else {
      minHeight = std::max(minHeight, coinHeight + static_cast<int64_t>(sequence & Mask) - 1);
    }
  }

  if (minHeight >= static_cast<int64_t>(context.Height) || minTime >= context.MedianTimePast) {
    error = "bad-txns-nonfinal";
    return false;
  }
  return true;
}

// A spent coin as the rules see it: its utxo record and coin word. SigOps is policy's, left zero
static inline CPrevout prevoutOf(const Script::CUnspentOutputInfo &info, uint32_t meta)
{
  const uint8_t flags = BC::DB::utxoMetaFlags(meta);
  return {info.Value, info.Type, BC::DB::utxoMetaHeight(meta), (flags & BC::DB::EUtxoCoinbase) != 0, (flags & BC::DB::EUtxoPegout) != 0, 0};
}

// Core's GetMedianTimePast: the median time of the block and the ten before it
template<typename IndexTy>
int64_t medianTimePast(const IndexTy *index)
{
  int64_t times[11];
  unsigned count = 0;
  for (; index && count < 11; index = index->Prev) {
    // Insertion: eleven values at most
    unsigned i = count++;
    for (; i > 0 && times[i - 1] > index->Header.Time; i--)
      times[i] = times[i - 1];
    times[i] = index->Header.Time;
  }
  return count ? times[count / 2] : 0;
}

// The context the transactions of a block are checked in. ancestorAt(height): the block at that
// height on the chain under it, which BIP68 time locks count from; it outlives the context
template<typename IndexTy, typename AncestorTy>
CTxContext blockTxContext(const IndexTy &index, const AncestorTy &ancestorAt)
{
  CTxContext context;
  context.Height = index.Height;
  context.BlockTime = index.Header.Time;
  context.MedianTimePast = medianTimePast(index.Prev);
  context.MedianTimePastAt = [&ancestorAt](uint32_t height) { return medianTimePast(ancestorAt(height)); };
  return context;
}

// The transactions of a block past the coinbase, every spent coin linked: checkTx(tx, prevouts,
// fee, error) is the coin's checkTransactionChainstate. The fees add up in range, as Core's
// ConnectBlock sums them
template<typename BlockTy, typename LinkedTy, typename CheckTxTy>
bool validateBlockTransactions(const BlockTy &block, const LinkedTy &linkedOutputs, int64_t maxMoney, CheckTxTy checkTx, int64_t &fees, std::string &error)
{
  std::vector<CPrevout> prevouts;
  size_t ordinal = 0;
  fees = 0;
  for (size_t i = 1; i < block.Vtx.size(); i++) {
    const auto &tx = block.Vtx[i];
    const auto &linkedTx = linkedOutputs.Tx[i].TxIn;
    prevouts.resize(tx.TxIn.size());
    for (size_t j = 0; j < tx.TxIn.size(); j++, ordinal++)
      prevouts[j] = prevoutOf(*reinterpret_cast<const Script::CUnspentOutputInfo*>(linkedTx[j].data()), linkedOutputs.Meta[ordinal]);

    int64_t fee = 0;
    if (!checkTx(tx, prevouts.data(), fee, error))
      return false;
    fees += fee;
    if (fees > maxMoney) {
      error = "bad-txns-accumulated-fee-outofrange";
      return false;
    }
  }
  return true;
}

// The coinbase takes no more than the subsidy and the fees (Core's bad-cb-amount)
template<typename BlockTy>
bool validateCoinbaseAmount(const BlockTy &block, int64_t subsidy, int64_t fees, std::string &error)
{
  int64_t valueOut = 0;
  for (const auto &out: block.Vtx[0].TxOut)
    valueOut += out.Value;
  if (valueOut > subsidy + fees) {
    error = "bad-cb-amount";
    return false;
  }
  return true;
}
}

template<typename X>
bool validateUnexpectedWitness(const typename X::BlockIndex &index, const typename X::Proto::CBlock &block, const typename X::ChainParams &chainParams, std::string &error) {
  bool result = !(index.Height < chainParams.SegwitHeight && block.validationData.HasWitness);
  error = "unexpected-witness-data";
  return result;
}

template<typename X>
bool validateAmount(const typename X::Proto::ValidationData&, const typename X::Proto::CTransaction&, const typename X::ChainParams&, std::string&)
{
  return true;
}
