// Copyright (c) 2020 Ivan K.
// Copyright (c) 2020 The BCNode developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#pragma once

#include "proto.h"
#include "BTC/btc.h"
#include "BTC/validation.h"
#include "BTC/merkleTree.h"
#include <string.h>

namespace ZEC {

namespace DB {
class UTXODb;
}

  // Using BTC serialization protocol
  using BTC::Io;
  using BTC::serialize;
  using BTC::unserialize;
  using BTC::unserializeAndCheck;
  using BTC::unpack2;
}

namespace ZEC {
class CSubsidy;

class Configuration {
public:
  static constexpr size_t MaxBlockSize = 2000000;
  // Consensus: Zcash's MAX_BLOCK_SIGOPS
  static constexpr unsigned MaxBlockSigOps = 20000;
  static constexpr uint32_t BlocksFileLimit = BTC::Configuration::BlocksFileLimit;
  static constexpr size_t DefaultBlockCacheSize = 256*1048576;
  static constexpr uint64_t RationalPartSize = 100000000ULL;
  // Consensus: Zcash's MAX_MONEY, the same as Bitcoin's
  static constexpr int64_t MaxMoney = BTC::Configuration::MaxMoney;
  // Mempool policy. The fees are Bitcoin Core 28's, not checked against this coin's own node
  static constexpr int64_t MinRelayTxFee = 1000;
  static constexpr int64_t DustRelayTxFee = 3000;
  static constexpr bool FeeRoundsUp = false;
  static constexpr size_t MaxStandardScriptSigSize = 1650;
  static constexpr size_t MaxOpReturnRelay = 83;
  // No segwit: witness outputs are not standard
  static constexpr bool HasWitness = false;

  static constexpr const char *ProjectName = "ZCash";
  static constexpr const char *TickerName = "ZEC";
  static constexpr const char *DefaultDataDir = "bcnodezec";
  static constexpr const char *UserAgent = "/bcnode/zec-0.1/";
  static constexpr uint32_t ProtocolVersion = 170013;
  // zcashd's MAX_HEADERS_RESULTS: a header with its Equihash solution is 1.5 KB
  static constexpr size_t MaxHeadersResults = 160;
  static constexpr uint64_t ServicesEnabled = static_cast<uint64_t>(BTC::Proto::EServices::Network);

  // What a block creates by the schedule: the coinbase may take no more, besides the fees
  using Subsidy = ZEC::CSubsidy;
};

using Script = BTC::Script;

namespace Common {
  // What the block's place in the chain says about it; Bitcoin's answer applies
  // unchanged, the pinned repeats are empty and BIP34Height carries the rest
  using BTC::Common::fillChainContext;

  // Inherit BTC chain params
  using ChainParams = BTC::Common::ChainParamsTy<ZEC::Proto>;

  enum NetwordIdTy {
    NetworkIdMain = 0,
    NetworkIdTestnet,
    NetworkIdRegtest
  };

  using BlockIndex = BTC::Common::BlockIndexTy<ZEC::Proto>;
  using CIndexCacheObject = BTC::Common::CIndexCacheObject;
  using CheckConsensusCtx = BTC::Common::CheckConsensusCtx;

  bool setupChainParams(ChainParams *params, const char *network);
  static inline bool hasWitness() { return false; }
  // Blocks a coinbase output waits before it may be spent (Core's COINBASE_MATURITY)
  static inline uint32_t coinbaseMaturity(const ChainParams&, uint32_t) { return 100; }

  unsigned getBlockGeneration(const ChainParams &chainParams, ZEC::Common::BlockIndex *index);

  static inline void initializeValidationContext(const Proto::CBlock &block, Proto::CBlockValidationData &ctx) { BTC::validationDataInitialize(block, ctx); }

  bool checkBlockStandalone(const Proto::CBlock &block,
                            Proto::CBlockValidationData &validation,
                            const ChainParams &chainParams,
                            std::string &error);
  bool checkBlockContextual(const BlockIndex &index,
                            const Proto::CBlock &block,
                            Proto::CBlockValidationData &validation,
                            const Proto::CBlockLinkedOutputs &linkedOutputs,
                            const ChainParams &chainParams,
                            std::string &error);
  // With the coins it spends linked: zcashd's ConnectBlock short of the scripts - every
  // transaction's checkTransactionChainstate, the fees and the coinbase final; its amount is not
  // checked yet. ancestorAt(height): the block at that height on the chain under this one
  bool checkBlockChainstate(const BlockIndex &index,
                            const Proto::CBlock &block,
                            const Proto::CBlockValidationData &validation,
                            const Proto::CBlockLinkedOutputs &linkedOutputs,
                            const std::function<const BlockIndex*(uint32_t)> &ancestorAt,
                            const ChainParams &chainParams,
                            std::string &error);

  // A transaction alone: Core's CheckTransaction
  bool checkTransactionStandalone(const Proto::CTransaction &tx, const ChainParams &chainParams, std::string &error);
  // With the coins it spends, for the block it would enter: CheckTxInputs and IsFinalTx. Sets
  // the fee once the input values pass
  bool checkTransactionChainstate(const Proto::CTransaction &tx,
                                  const BTC::CPrevout *prevouts,
                                  const BTC::CTxContext &context,
                                  const ChainParams &chainParams,
                                  int64_t &fee,
                                  std::string &error);
  // Mempool policy on the transaction alone and with the outputs it spends: what this coin's node
  // asks beyond consensus (BTC/policy.h)
  bool checkPolicyStandalone(const Proto::CTransaction &tx, const BTC::CTxCost &cost, std::string &error);
  bool checkPolicyContextual(const Proto::CTransaction &tx,
                             const BTC::CPrevout *prevouts,
                             const BTC::CTxContext &context,
                             const BTC::CTxCost &cost,
                             int64_t fee,
                             std::string &error);
  // The longest transaction checkPolicyStandalone can pass: the network drops longer ones unparsed
  size_t maxStandardTxSize();

  // Scripts (BTC/btc.h). Zcash signs digests of its own (ZIP-143, 243, 244), none of them here:
  // nothing is checked and every spend is taken as valid
  uint32_t blockScriptFlags(const BlockIndex &index, const ChainParams &chainParams);
  bool checkBlockScripts(const BlockIndex &index,
                         const Proto::CBlock &block,
                         const Proto::CBlockLinkedOutputs &linkedOutputs,
                         const ChainParams &chainParams,
                         size_t firstTx,
                         size_t lastTx,
                         bool signatures,
                         CScriptCheckResult &result);
  BTC::EScriptRefusal checkPolicyScripts(const Proto::CTransaction &tx,
                                         std::span<const Script::CUnspentOutputInfo* const> spent,
                                         std::string &error,
                                         BTC::CScriptCount &count);

  bool checkPow(const Proto::CBlockHeader &header, uint32_t nBits, CheckConsensusCtx &, const UInt<256> &powLimit);
  UInt<256> GetBlockProof(const Proto::CBlockHeader &header);

  static inline UInt<256> GetBlockProof(const Proto::CBlockHeader &header, const ChainParams&) { return GetBlockProof(header); }
  // zcashd's getdifficulty measures against the proof of work limit, not Bitcoin's base
  static inline double GetDifficulty(const Proto::CBlockHeader &header, const ChainParams &chainParams) {
    return BTC::Common::compactDifficulty(header.Bits, uint256GetCompact(chainParams.powLimit));
  }
  // An Equihash proof is a solution: getnetworksolps
  static inline const char *hashrateUnit() { return "Sol/s"; }
  static inline double hashrateScale(const ChainParams&) { return 1.0; }
  static inline void checkConsensusInitialize(CheckConsensusCtx&) {}
  static inline bool checkConsensus(const Proto::CBlockHeader &header, CheckConsensusCtx &ctx, ChainParams &chainParams) { return checkPow(header, header.Bits, ctx, chainParams.powLimit); }
  static inline void checkConsensusMulti(const Proto::CBlockHeader *const *headers,
                                         size_t count,
                                         CheckConsensusCtx &ctx,
                                         ChainParams &chainParams,
                                         bool *results) {
    for (size_t i = 0; i < count; i++)
      results[i] = checkConsensus(*headers[i], ctx, chainParams);
  }
};

// zcashd's GetBlockSubsidy (ZIP 208): the founders' reward, the development fund and the lockbox
// are shares of it, the miner gets the rest
class CSubsidy {
public:
  static int64_t of(const Common::BlockIndex &index, const Common::ChainParams &chainParams);
};

class X {
public:
  using BlockIndex = ZEC::Common::BlockIndex;
  using ChainParams = ZEC::Common::ChainParams;
  using Configuration = ZEC::Configuration;
  using Proto = ZEC::Proto;
  using UTXODb = ZEC::DB::UTXODb;
  template<typename T> using Io = BTC::Io<T>;
};
}
