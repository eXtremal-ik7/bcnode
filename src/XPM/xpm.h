// Copyright (c) 2020 Ivan K.
// Copyright (c) 2020 The BCNode developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#pragma once

#include "proto.h"

#include "BTC/blockIndex.h"
#include "BTC/defaults.h"
#include "BTC/scriptFlags.h"
#include "BTC/validation.h"
#include "BTC/merkleTree.h"
#include "common/utils.h"

#include <string.h>
#include <functional>

namespace XPM {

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

namespace XPM {
class CSubsidy;

class Configuration {
public:
  static constexpr size_t MaxBlockSize = BTC::Common::MaxBlockSize;
  // Consensus: Primecoin's MAX_BLOCK_SIGOPS_COST / WITNESS_SCALE_FACTOR, as Bitcoin's
  static constexpr unsigned MaxBlockSigOps = 20000;
  static constexpr uint32_t BlocksFileLimit = BTC::Common::BlocksFileLimit;
  static constexpr size_t DefaultBlockCacheSize = 256*1048576;
  static constexpr uint64_t RationalPartSize = 100000000ULL;
  // Consensus: Primecoin's MAX_MONEY (Bitcoin's) and MIN_TXOUT_AMOUNT
  static constexpr int64_t MaxMoney = 21000000LL * 100000000LL;
  static constexpr int64_t MinTxOutAmount = 1000000;
  // Mempool policy. The fees are Bitcoin Core 28's, not checked against this coin's own node
  static constexpr int64_t MinRelayTxFee = 1000;
  static constexpr int64_t DustRelayTxFee = 3000;
  static constexpr bool FeeRoundsUp = false;
  static constexpr int32_t MaxStandardTxVersion = 1;
  static constexpr uint32_t MinStandardTxNonWitnessSize = 82;
  // Primecoin's own limit
  static constexpr size_t MaxStandardScriptSigSize = 500;
  static constexpr size_t MaxOpReturnRelay = 83;
  // Segwit never activated: witness outputs are not standard
  static constexpr bool HasWitness = false;
  // The mempool's script flags, Primecoin 0.16.3: P2SH alone is mandatory; no LOW_S and no
  // taproot among the standard ones
  static constexpr uint32_t MandatoryScriptFlags = BTC::EScriptP2SH;
  static constexpr uint32_t StandardScriptFlags =
    MandatoryScriptFlags | BTC::EScriptDerSig | BTC::EScriptStrictEnc | BTC::EScriptMinimalData | BTC::EScriptNullDummy |
    BTC::EScriptDiscourageUpgradableNops | BTC::EScriptCleanStack | BTC::EScriptMinimalIf | BTC::EScriptNullFail |
    BTC::EScriptCheckLockTimeVerify | BTC::EScriptCheckSequenceVerify | BTC::EScriptWitness |
    BTC::EScriptDiscourageUpgradableWitnessProgram | BTC::EScriptWitnessPubKeyType | BTC::EScriptConstScriptCode;

  static constexpr const char *ProjectName = "Primecoin";
  static constexpr const char *TickerName = "XPM";
  static constexpr const char *DefaultDataDir = "bcnodexpm";
  static constexpr const char *UserAgent = "/bcnode/xpm-0.1/";
  static constexpr uint32_t ProtocolVersion = 70002;
  // Primecoin Core's MAX_HEADERS_RESULTS, Bitcoin's
  static constexpr size_t MaxHeadersResults = 2000;
  static constexpr uint64_t ServicesEnabled = static_cast<uint64_t>(BTC::Proto::EServices::Network);

  // What a block creates by the schedule: the coinbase may take no more, besides the fees
  using Subsidy = XPM::CSubsidy;
  // The counts and the money of a block, checked on the way (common/blockFacts.h)
  using BlockFacts = BTC::CBlockFactsTy<Configuration>;
};

using Script = BTC::Script;

namespace Common {
  // What the block's place in the chain says about it; Bitcoin's answer applies
  // unchanged, the pinned repeats are empty and BIP34Height carries the rest
  using BTC::Common::fillChainContext;

  enum NetwordIdTy {
    NetworkIdMain = 0,
    NetworkIdTestnet
  };

  using BlockIndex = BTC::Common::BlockIndexTy<XPM::Proto>;
  using CIndexCacheObject = BTC::Common::CIndexCacheObject;

  struct ChainParams {
    int networkId;
    uint32_t magic;
    XPM::Proto::CBlock GenesisBlock;
    // No feed carries the genesis block, so the databases see it only if this asks for it;
    // like Bitcoin's, XPM's genesis coinbase is unspendable and stays out of them
    bool ConnectGenesis = false;

    uint32_t BIP34Height;
    // DERSIG and CHECKLOCKTIMEVERIFY by height; never on the main network
    uint32_t BIP66Height = BTC::Common::NeverHeight;
    uint32_t BIP65Height = BTC::Common::NeverHeight;
    // No BIP30 repeats on XPM; kept for the shared HTTP code
    std::vector<BTC::Common::CBIP30Repeat> BIP30Repeats;

    // Prefixes
    std::vector<uint8_t> PublicKeyPrefix;
    std::vector<uint8_t> ScriptPrefix;
    // No segwit on XPM; kept for the shared HTTP code
    std::string Bech32Prefix;

    // Network
    uint16_t DefaultPort;
    uint16_t DefaultRPCPort;
    std::vector<const char*> DNSSeeds;

    // XPM specific
    uint32_t minimalChainLength;
  };

  struct CheckConsensusCtx {
    mpz_t bnPrimeChainOrigin;
    mpz_t bn;
    mpz_t exp;
    mpz_t EulerResult;
    mpz_t FermatResult;
    mpz_t two;
  };

  bool setupChainParams(ChainParams *params, const char *network);
  void initialize();
  static inline bool hasWitness() { return false; }
  // Blocks a coinbase output waits before it may be spent (Core's COINBASE_MATURITY)
  static inline uint32_t coinbaseMaturity(const ChainParams&, uint32_t) { return 3000; }

  UInt<256> GetBlockProof(const XPM::Proto::CBlockHeader &header, const ChainParams &chainParams);

  // Primecoin's getdifficulty: the chain length the bits ask for, its fraction in the low 24 bits
  static inline double GetDifficulty(const XPM::Proto::CBlockHeader &header, const ChainParams&) {
    return header.Bits / 16777216.0;
  }
  // A prime chain is no hash. The protocol counts a chain one longer as 32 times the work
  // (GetBlockProof), so the work per second is put as chains of length 10 found per day, the
  // cpd miners report; a client turns it to cpd of another length by that ratio
  static constexpr unsigned HashrateChainLength = 10;
  static inline const char *hashrateUnit() { return "cpd/10"; }
  double hashrateScale(const ChainParams &chainParams);

  // Consensus (PoW)
  void checkConsensusInitialize(CheckConsensusCtx &ctx);
  bool checkConsensus(const XPM::Proto::CBlockHeader &header, CheckConsensusCtx &ctx, ChainParams &chainParams);
  static inline void checkConsensusMulti(const XPM::Proto::CBlockHeader *const *headers,
                                         size_t count,
                                         CheckConsensusCtx &ctx,
                                         ChainParams &chainParams,
                                         bool *results) {
    for (size_t i = 0; i < count; i++)
      results[i] = checkConsensus(*headers[i], ctx, chainParams);
  }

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
  // With the coins it spends linked: Core's ConnectBlock short of the scripts - every transaction's
  // checkTransactionChainstate, the fees, the coinbase final and within the subsidy and the fees.
  // ancestorAt(height): the block at that height on the chain under this one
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

  // Scripts, as Bitcoin's (BTC/btc.h). Primecoin's flags of a block: P2SH from the start, DERSIG
  // and CHECKLOCKTIMEVERIFY by height. Segwit never activated; CSV is a versionbits deployment
  // that failed on the main network, and its state on the test one is not in the sources: left off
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
};

// The subsidy follows the difficulty: 999 coins over the square of the chain length
class CSubsidy {
public:
  static int64_t of(const Common::BlockIndex &index, const Common::ChainParams &chainParams);
};

class X {
public:
  using BlockIndex = XPM::Common::BlockIndex;
  using ChainParams = XPM::Common::ChainParams;
  using Configuration = XPM::Configuration;
  using Proto = XPM::Proto;
  using UTXODb = XPM::DB::UTXODb;
  template<typename T> using Io = BTC::Io<T>;
};

}

