// Copyright (c) 2020 Ivan K.
// Copyright (c) 2020 The BCNode developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#pragma once

// What the databases of this chain answer, and what they answer it with. A
// menu and not a base class: a database picks the interfaces it serves and
// hands them out through BaseInterface::interface(), so a caller that only
// reads never sees the connect side - and a database that only writes never
// sees this file

#include "BC/script.h"
#include "common/factsHours.h"
#include "common/blockLayout.h"
#include "common/blockDataBase.h"
#include "libpow/uint.h"

#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace BC {
namespace DB {

// Interfaces
enum EInterfaceTy {
  EIQueryTransaction = 0,
  EIQueryAddrHistory,
  EIQueryAddr,
  EIQuerySpent,
  EIQueryBlockStats
};

struct CQueryTransactionResult {
  BC::Proto::CTransaction Tx;
  BC::Proto::CTxLinkedOutputs LinkedOutputs;
  // Set when the transaction is found
  BC::Common::BlockIndex *Index = nullptr;
  uint32_t TxNum;
  bool Found = false;
  bool DataCorrupted = false;
};

// The block a row of txinfo belongs to; null when it is not on the chain: the number was taken from
// a database before a reorganization, and the height has another block now
BC::Common::BlockIndex *blockByTxInfo(BlockInMemoryIndex &blockIndex, uint64_t txNum, const CTxInfo &txInfo);

// The transaction a row of txinfo describes and its linked outputs: out of the block still held in
// memory, or exactly their bytes out of the files
bool readTransactionAt(BC::Common::BlockIndex *index,
                       const CTxInfo &txInfo,
                       BlockDatabase &blockDb,
                       CQueryTransactionResult &result);

// A transaction of a stored block
struct CStoredTx {
  BC::Proto::TxHashTy TxId;
  uint32_t Size;
  BC::Proto::CTransaction Tx;
  BC::Proto::CTxLinkedOutputs LinkedOutputs;
};

enum class EStoredTxsResult {
  Done,
  // The places of the transactions are not in txinfo: no database of the archive needs it, or the
  // block is not there yet
  NotNumbered,
  Corrupted
};

// The transactions of a stored block from this one on, limit of them at most, and how many the
// block has: their own bytes are read, not the block
EStoredTxsResult readStoredTxs(const BC::Common::BlockIndex *index,
                               uint64_t offset,
                               uint64_t limit,
                               BlockDatabase &blockDb,
                               uint64_t &txCount,
                               std::vector<CStoredTx> &txs);

// What a transaction did to an address: none of its inputs is the address's; some are, and an
// output goes elsewhere (one without an address counts as elsewhere); every output comes back
enum class EAddrTxDirection : uint8_t {
  In = 0,
  Out,
  Self
};

// A transaction in the history of an address
struct CAddrHistoryTx {
  BC::Proto::TxHashTy TxId;
  uint32_t Height;
  bool Coinbase;
  // Where the transaction lies; addrhistorydb.denorm does not know it
  std::optional<CTxInfo> TxInfo;
  // Null when the transaction has just left the chain. addrhistorydb.denorm finds the block by the
  // height alone: right after a reorganization it may be the one that took the place
  BC::Common::BlockIndex *Index;
  EAddrTxDirection Direction;
  // The balance of the address before the transaction and right after it
  BC::Proto::BalanceType Before;
  BC::Proto::BalanceType After;
};

struct CQueryAddrHistory {
  std::vector<CAddrHistoryTx> Items;
  size_t TotalTxCount = 0;
};

class ITransactionDb {
public:
  virtual bool queryTransaction(const BC::Proto::TxHashTy &txid,
                                BlockInMemoryIndex &blockIndex,
                                BlockDatabase &blockDb,
                                CQueryTransactionResult &result) = 0;
};

class IAddrHistoryDb {
public:
  // A page of the history: from its beginning when ascending, from the newest transaction otherwise.
  // An unknown address has an empty history; false when the history could not be read
  virtual bool queryAddrHistory(const BC::Script::CAddress &address,
                                uint64_t offset,
                                uint64_t limit,
                                bool ascending,
                                BlockInMemoryIndex &blockIndex,
                                BlockDatabase &blockDb,
                                CQueryAddrHistory &result) = 0;
};

// Cumulative per-address counters; also serves as the in-memory delta
// (all fields are additive, negative deltas use two's complement wrap).
// Received/Sent are 128-bit - lifetime turnover is not bounded by the supply,
// a busy DOGE wallet passes 2^64 satoshi within a few years. Mined counts
// created coins only, so it is supply-bounded and takes the per-coin width
#pragma pack(push, 1)
struct CAddrValue {
  UInt<128> Received;
  UInt<128> Sent;
  BC::Proto::BalanceType Mined{};
  // The chain-wide transaction count outgrows uint32 in the foreseeable
  // future, and the input/output counters run ahead of it
  uint64_t TxCount = 0;
  uint64_t TxInCount = 0;
  uint64_t TxOutCount = 0;
  uint64_t MinedTxCount = 0;

  void merge(const CAddrValue &delta) {
    Received += delta.Received;
    Sent += delta.Sent;
    Mined += delta.Mined;
    TxCount += delta.TxCount;
    TxInCount += delta.TxInCount;
    TxOutCount += delta.TxOutCount;
    MinedTxCount += delta.MinedTxCount;
  }

  void negate() {
    Received = -Received;
    Sent = -Sent;
    Mined = -Mined;
    TxCount = 0 - TxCount;
    TxInCount = 0 - TxInCount;
    TxOutCount = 0 - TxOutCount;
    MinedTxCount = 0 - MinedTxCount;
  }

  bool isNull() const {
    return Received.isZero() && Sent.isZero() && Mined == 0u &&
           TxCount == 0 && TxInCount == 0 && TxOutCount == 0 && MinedTxCount == 0;
  }
};
#pragma pack(pop)

class IAddrDb {
public:
  // How deep queryTop goes
  static constexpr size_t MaxTopDepth = 1000;

  virtual bool queryAddr(const BC::Script::CAddress &address, CAddrValue &result) = 0;
  virtual bool queryTop(const std::string &index, size_t offset, size_t limit,
                        std::vector<std::pair<BC::Script::CAddress, CAddrValue>> &result) = 0;
};

// The input that took an output. The height bounds a walk down the spend graph without reading the
// spending transaction. spentdb.denorm stores it as it is
#pragma pack(push, 1)
struct CSpentValue {
  BC::Proto::TxHashTy SpentBy;  // txid of the spending transaction
  uint32_t InputIndex;          // its input taking this output
  uint32_t Height;              // height of the block holding the spender
};
#pragma pack(pop)

static_assert(sizeof(CSpentValue) == sizeof(BC::Proto::TxHashTy) + 2 * sizeof(uint32_t),
              "unexpected padding in CSpentValue");

struct CQuerySpentResult {
  CSpentValue Value;
  bool Found = false;
};

class ISpentDb {
public:
  // Every output of one transaction, result sized to count: what a transaction
  // page needs, one call instead of a lookup per output. False when the spenders
  // could not be read
  virtual bool querySpentOutputs(const BC::Proto::TxHashTy &txid,
                                 uint32_t count,
                                 BlockDatabase &blockDb,
                                 std::vector<CQuerySpentResult> &result) = 0;
};

// The facts of a block as its connect found them (common/blockFacts.h)
class IBlockStatsDb {
public:
  // False while the database has none of this very block: it is behind, or still holds the block a
  // reorganization replaced at the height
  virtual bool queryBlockFacts(const BC::Common::BlockIndex &index, CBlockFacts &facts) const = 0;
  // The facts by the hour up to the block the database is at, null before they are loaded
  virtual CFactsHours::CSnapshotRef factsHours() const = 0;
};

}
}
