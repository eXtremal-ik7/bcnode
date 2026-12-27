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

// The back reference a transaction does not carry: which input of which
// transaction took a given output. Complement of utxodb over the same key
// space - an output the chain created is either there (unspent) or here
// (spent). Pure append on the write path: connect writes marks from data it
// already holds and reads nothing back
class SpentDb : public CChainDb<dbengine::CKvBase<COutpointKey>>, public ISpentDb {
public:
  SpentDb() : CChainDb<dbengine::CKvBase<COutpointKey>>("spentdb.denorm") {}
  virtual ~SpentDb() {}

  void *interface(int interface) final {
    switch (interface) {
      case EIQuerySpent : return static_cast<ISpentDb*>(this);
      default: return nullptr;
    }
  }

  bool querySpent(const BC::Proto::TxHashTy &txid, uint32_t index, CQuerySpentResult &result) final;
  bool querySpentOutputs(const BC::Proto::TxHashTy &txid, uint32_t count, std::vector<CQuerySpentResult> &result) final;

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

  // The writes of one block; the sink is the live era or a segment layer under construction
  template<dbengine::KvSink<COutpointKey> CSink> void walkBlock(const CBlockRef &ref, CSink &sink);
  // The layer of a batch, built by a wave; the database is not touched
  std::unique_ptr<dbengine::CKvSegmentLayers<COutpointKey>> buildSegmentLayer(CBlockBatch batch, CParallelRunner &runner);

  dbengine::CKvSegmentWrites<COutpointKey, CSpentValue> SegmentWrites_;
};

}
}
