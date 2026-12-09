// Copyright (c) 2020 Ivan K.
// Copyright (c) 2020 The BCNode developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#pragma once

#include "db/common.h"
#include "db/queries.h"
#include "db/chaindb.h"
#include "dbengine/kvbase.h"

namespace BC {
namespace DB {

class TxDb :
  public CChainDb<dbengine::CKvBase<BC::Proto::TxHashTy>>,
  public ITransactionDb {
public:
  TxDb() : CChainDb<dbengine::CKvBase<BC::Proto::TxHashTy>>("txdb.full") {}
  virtual ~TxDb() {}

  void *interface(int interface) {
    switch (interface) {
      case EIQueryTransaction : return static_cast<ITransactionDb*>(this);
      default: return nullptr;
    }
  }

  bool queryTransaction(const BC::Proto::TxHashTy &txid,
                        BlockInMemoryIndex &blockIndex,
                        BlockDatabase &blockDb,
                        CQueryTransactionResult &result);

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
  // The height and not the block hash: this database only ever holds rows of the
  // connected chain (disconnect erases them), so a height names one block
  struct CLogData {
    uint32_t Height;
    uint32_t Index;
  };

  uint32_t version() final { return 1; }
  bool initializeImpl(config4cpp::Configuration *cfg);

  // The records of a block, to the live era or to a segment layer
  template<dbengine::KvSink<BC::Proto::TxHashTy> CSink> void walkBlock(const CBlockRef &ref, CSink &sink);
  std::unique_ptr<dbengine::CKvSegmentLayers<BC::Proto::TxHashTy>> buildSegmentLayer(CBlockBatch batch, CParallelRunner &runner);

  dbengine::CKvSegmentBlobWrites<BC::Proto::TxHashTy> SegmentWrites_;
};

}
}
