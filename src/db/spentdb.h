// Copyright (c) 2020 Ivan K.
// Copyright (c) 2020 The BCNode developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#pragma once

#include "db/common.h"
#include "db/queries.h"
#include "db/chaindb.h"
#include "dbengine/kvbase.h"
#include "db/outpointKey.h"

namespace config4cpp {
class Configuration;
}

namespace BC {
namespace DB {

// What spentdb stores: the spending transaction by its number in txinfo
#pragma pack(push, 1)
struct CSpentRef {
  CTxNum SpentBy;
  uint32_t InputIndex;
};
#pragma pack(pop)

static_assert(sizeof(CSpentRef) == sizeof(CTxNum) + sizeof(uint32_t));

// The back reference a transaction does not carry: which input of which
// transaction took a given output. Complement of utxodb over the same key
// space - an output the chain created is either there (unspent) or here
// (spent). Pure append on the write path: connect writes marks from data it
// already holds and reads nothing back.
// CValue is what it keeps of the spender: its number in txinfo (CSpentRef), or everything the
// reply takes (CSpentValue) - four times the size and no read of txinfo
template<typename CValue>
class CSpentDb : public CChainDb<dbengine::CKvBase<COutpointKey>>, public ISpentDb {
public:
  static constexpr bool ByTxInfo = std::is_same_v<CValue, CSpentRef>;

  CSpentDb() : CChainDb<dbengine::CKvBase<COutpointKey>>(ByTxInfo ? "spentdb" : "spentdb.denorm") {}
  virtual ~CSpentDb() {}

  bool needsTxInfo() const final { return ByTxInfo; }

  void *interface(int interface) final {
    switch (interface) {
      case EIQuerySpent : return static_cast<ISpentDb*>(this);
      default: return nullptr;
    }
  }

  bool querySpentOutputs(const BC::Proto::TxHashTy &txid,
                         uint32_t count,
                         BlockDatabase &blockDb,
                         std::vector<CQuerySpentResult> &result) final;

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
  uint32_t version() final { return 1; }
  bool initializeImpl(config4cpp::Configuration *cfg) final;
  // The outputs of a transaction are read together: they share a shard, and the filters know
  // transactions and not outputs
  void engineOptions(dbengine::CKvEngine<COutpointKey>::CConfig &cfg) final { cfg.ShardByPrefix = true; }
  void columnFamilyOptions(const std::string &name, rocksdb::ColumnFamilyOptions &options, const std::shared_ptr<rocksdb::Cache> &blockCache) final;

  // The writes of one block; the sink is the live era or a segment layer under construction
  template<dbengine::KvSink<COutpointKey> CSink> void walkBlock(const CBlockRef &ref, CSink &sink);
  // The layer of a batch, built by a wave; the database is not touched
  std::unique_ptr<dbengine::CKvSegmentLayers<COutpointKey>> buildSegmentLayer(CBlockBatch batch, CParallelRunner &runner);

  dbengine::CKvSegmentWrites<COutpointKey, CValue> SegmentWrites_;
};

using SpentDb = CSpentDb<CSpentRef>;
using SpentDenormDb = CSpentDb<CSpentValue>;

}
}
