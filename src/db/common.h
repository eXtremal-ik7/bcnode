// Copyright (c) 2020 Ivan K.
// Copyright (c) 2020 The BCNode developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#pragma once

// The connect contract: what a database is to the chain, and in what shape the
// chain hands blocks to it. What the databases answer on the read side is a
// separate menu - queries.h - and nothing here knows about it

#include "common/blockDataBase.h"
#include "BC/script.h"

#include "config4cpp/Configuration.h"
#include <filesystem>
#include <span>
#include <type_traits>
#include <string>
#include <vector>

class CParallelRunner;

namespace BC {
namespace DB {

// What one transaction did to one address, its inputs and outputs folded: the address
// databases all start from this, so it is built once per block before any of them connects it.
// A coinbase is TxIndex 0; one that repeats an earlier coinbase (BIP30) pays nobody twice and
// comes with no money and no outputs
struct CAddrTouch {
  BC::Script::CAddress Address;
  uint32_t TxIndex;
  uint32_t InCount;
  uint32_t OutCount;
  BC::Proto::BalanceType Received;
  BC::Proto::BalanceType Sent;
};

// One block as a database sees it: the index and the three parsed pieces the
// walk reads. Pointers, because these live in an array. The index is not const
// only because the storage queue writes back where the block landed on disk -
// a database reads it and nothing more
struct CBlockRef {
  BC::Common::BlockIndex *Index = nullptr;
  const BC::Proto::CBlock *Block = nullptr;
  const BC::Proto::CBlockLinkedOutputs *LinkedOutputs = nullptr;
  const BC::Proto::CBlockValidationData *ValidationData = nullptr;
  // In transaction order; filled by the archive when a database of it asks (needsAddrTouches)
  std::span<const CAddrTouch> AddrTouches = {};
};

// The unit of a connect: blocks in chain order, applied as one operation, so
// the database ends up at the last of them. A block connected on its own is a
// batch of one. A disconnect has no such unit and takes a single block: it
// walks down a fork of unknown depth, a block at a time, off the hot path
using CBlockBatch = std::span<const CBlockRef>;

// A batch that becomes a layer of its own, built by a wave; a block connected on its own goes
// to the live era
static inline bool segmentBatch(CBlockBatch batch) { return batch.size() > 1; }

// The type of an address is its first byte and takes the low bits of it: the high ones are
// zero in every key and not worth a partition
static constexpr unsigned AddrPrefixSkipBits = 4;

// How much of a batch's walk a block is
static inline uint64_t walkWeight(const CBlockRef &ref) { return ref.Index->SerializedBlockSize; }

// What a database is to the chain: open it, tell it where the chain went, ask
// it to write. How it holds the window in between - published views, see
// kvbase.h - is none of the caller's business
class BaseInterface {
public:
  virtual ~BaseInterface() {}

  virtual bool initialize(BlockInMemoryIndex &blockIndex,
                          const std::filesystem::path &dbPath,
                          config4cpp::Configuration *cfg,
                          BC::Common::BlockIndex **forConnect,
                          std::vector<BC::Common::BlockIndex*> &forDisconnect) = 0;

  virtual void connect(CBlockBatch batch,
                       BlockInMemoryIndex &blockIndex,
                       BlockDatabase &blockDb) = 0;

  virtual void disconnect(const BC::Common::BlockIndex *index,
                          const BC::Proto::CBlock &block,
                          const BC::Proto::CBlockLinkedOutputs &linkedOutputs,
                          const BC::Proto::CBlockValidationData &validationData,
                          BlockInMemoryIndex &blockIndex,
                          BlockDatabase &blockDb) = 0;

  virtual void *interface(int interface) = 0;

  // The pool the database builds its segment layers on; none - every connect fills the live era
  virtual void setSegmentRunner(CParallelRunner*) {}

  // Whether connect reads CBlockRef::AddrTouches
  virtual bool needsAddrTouches() const { return false; }

  // Whether the database refers to transactions by their numbers in txinfo
  virtual bool needsTxInfo() const { return false; }

  // Windows attached but not flushed yet, over the admission limit: attach
  // cannot refuse, so whoever feeds connects must ask this before starting work
  virtual bool pipelineFull() const { return false; }

  virtual const std::string &name() const = 0;

  virtual void flush() = 0;

  // Second half of initialize, run once the startup catch-up is over: what a
  // database is better off building from the finished data than maintaining
  // block by block goes here
  virtual bool finishInitialBuild() = 0;

  // Wait out the work the writes left owing: until the backend has worked it
  // off, a speed measured over them counts bytes nobody finished writing
  virtual void settle() = 0;

  // Off over a sync, see Storage::holdCompaction
  virtual void setAutoCompaction(bool) {}
};

// The value of an output in the form the balance accumulators take. Bitcoin's shape keeps a
// signed int64 there, and UInt deletes its signed operands on purpose, so that one has to be
// carried across as unsigned; a coin whose amounts already outgrow 64 bits hands over its own
// wide type and must not be narrowed to make the same line compile
template<typename T>
static inline auto unsignedAmount(const T &value) {
  if constexpr (std::is_integral_v<T>)
    return static_cast<uint64_t>(value);
  else
    return value;
}

// Where a database keyed by txid starts its walk over a block. A BIP30 repeat
// brings a coinbase already stored under that key - the same transaction byte
// for byte - so rewriting it would only move the record to the newer block, and
// the remove that undoes it would take the twin's record with it while the twin
// is still connected. The chain params carry both inclusions for the query side
static inline size_t firstTx(const BC::Proto::CBlockValidationData &validationData) {
  return validationData.CoinbaseRepeat ? 1 : 0;
}

}
}
