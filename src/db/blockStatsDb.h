// Copyright (c) 2026 Ivan K.
// Copyright (c) 2026 The BCNode developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#pragma once

#include "common/factsHours.h"
#include "db/common.h"
#include "db/queries.h"
#include "db/chaindb.h"
#include "dbengine/kvbase.h"

namespace config4cpp {
class Configuration;
}

#pragma pack(push, 1)
// A height, high byte first: the disk keeps the blocks in chain order
struct CHeightKey {
  uint8_t Bytes[4];

  static CHeightKey of(uint32_t height) {
    CHeightKey key;
    key.Bytes[0] = static_cast<uint8_t>(height >> 24);
    key.Bytes[1] = static_cast<uint8_t>(height >> 16);
    key.Bytes[2] = static_cast<uint8_t>(height >> 8);
    key.Bytes[3] = static_cast<uint8_t>(height);
    return key;
  }

  uint32_t height() const {
    return (static_cast<uint32_t>(Bytes[0]) << 24) | (static_cast<uint32_t>(Bytes[1]) << 16) |
           (static_cast<uint32_t>(Bytes[2]) << 8) | Bytes[3];
  }

  friend bool operator==(const CHeightKey &a, const CHeightKey &b) { return memcmp(a.Bytes, b.Bytes, sizeof(a.Bytes)) == 0; }
};
#pragma pack(pop)

// Heights come in a row: the tables of the engine need every bit of them stirred
template<>
class std::hash<CHeightKey> {
public:
  size_t operator()(const CHeightKey &key) const noexcept {
    uint64_t x = key.height() + 0x9E3779B97F4A7C15ull;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
    return static_cast<size_t>(x ^ (x >> 31));
  }
};

namespace BC {
namespace DB {

// The facts of every block of the chain by its height (common/blockFacts.h), for the statistics:
// what a block index entry must not grow by. Written from the linked outputs of a connect, so
// nothing is read back. The facts by the hour are kept here as well, in memory: a scan of the
// database makes them at the start, the connects and the disconnects keep them
class BlockStatsDb : public CChainDb<dbengine::CKvBase<CHeightKey>>, public IBlockStatsDb {
public:
  explicit BlockStatsDb(const BC::Common::ChainParams &chainParams) :
      CChainDb<dbengine::CKvBase<CHeightKey>>("blockstatsdb"), ChainParams_(chainParams) {}
  virtual ~BlockStatsDb() {}

  void *interface(int interface) final {
    switch (interface) {
      case EIQueryBlockStats : return static_cast<IBlockStatsDb*>(this);
      default: return nullptr;
    }
  }

  bool queryBlockFacts(const BC::Common::BlockIndex &index, CBlockFacts &facts) const final;
  CFactsHours::CSnapshotRef factsHours() const final { return Hours_.current(); }

  // Once the database is open, before anything connects or disconnects: the hours of what it holds
  bool loadHours(BlockInMemoryIndex &blockIndex);

  void connect(CBlockBatch batch,
               BlockInMemoryIndex &blockIndex,
               BlockDatabase &blockDb) final;

  void disconnect(const BC::Common::BlockIndex *index,
                  const BC::Proto::CBlock &block,
                  const BC::Proto::CBlockLinkedOutputs &linkedOutputs,
                  const BC::Proto::CBlockValidationData &validationData,
                  BlockInMemoryIndex &blockIndex,
                  BlockDatabase &blockDb) final;

private:
  struct CValue {
    // Which block of the height the facts are of (CBlockFactsOf::id)
    uint64_t BlockId;
    CBlockFacts Facts;
    // The block time made monotonic: the hour the block counts in, and where a disconnect leaves
    // the time of the chain
    uint32_t TimeMax;
  };

  // The heights a piece of the scan at the start reads
  static constexpr uint32_t ScanPieceHeights = 1u << 16;

  uint32_t version() final { return 1; }
  bool initializeImpl(config4cpp::Configuration *cfg) final;

  bool readValue(uint32_t height, CValue &value) const;
  // The facts of a block of a batch on its way
  void countBlock(const CBlockRef &ref, CValue &value);
  // The batch to the hours, once it is in the database
  void countHours(CBlockBatch batch);

  const BC::Common::ChainParams &ChainParams_;
  dbengine::CKvSegmentWrites<CHeightKey, CValue> SegmentWrites_;
  CFactsHours Hours_;
  // The hours lost a block (one off their tip, or a record missing): they stay where they are
  // from then on
  bool HoursStopped_ = false;
  // The block time made monotonic at the tip of the database
  uint32_t TimeMax_ = 0;
  // The records of a batch on its way, by its order
  std::vector<CValue> Values_;
};

}
}
