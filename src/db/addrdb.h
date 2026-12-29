// Copyright (c) 2026 Ivan K.
// Copyright (c) 2026 The BCNode developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#pragma once

#include "BC/script.h"
#include "common/intrusive_ptr.h"
#include "db/common.h"
#include "db/queries.h"
#include "db/chaindb.h"
#include "dbengine/kvmerge.h"

namespace BC {
namespace DB {

class AddrDb :
  public CChainDb<dbengine::CKvMergeBase<BC::Script::CAddress, CAddrValue>>,
  public IAddrDb {

public:
  AddrDb() : CChainDb<dbengine::CKvMergeBase<BC::Script::CAddress, CAddrValue>>("addrdb") {
    // The metric width is the column's own - per-coin for the balance. New
    // indexes register at the end: the order is the stored id, and shifting
    // it degenerates the xcfg diff to drop-all+rebuild
    registerIndex("balance", sizeof(BC::Proto::BalanceType),
                  [](const CAddrValue &value) -> UInt<128> { return value.Received - value.Sent; });
    registerIndex("tx_count", sizeof(uint64_t),
                  [](const CAddrValue &value) -> UInt<128> { return UInt<128>(value.TxCount); });
    registerIndex("total_received", sizeof(UInt<128>),
                  [](const CAddrValue &value) -> UInt<128> { return value.Received; });
  }
  virtual ~AddrDb() {}

  void *interface(int interface) {
    switch (interface) {
      case EIQueryAddr : return static_cast<IAddrDb*>(this);
      default: return nullptr;
    }
  }

  bool queryAddr(const BC::Script::CAddress &address, CAddrValue &result) final;
  bool queryTop(const std::string &index, size_t offset, size_t limit,
                std::vector<std::pair<BC::Script::CAddress, CAddrValue>> &result) final;

  uint32_t version() final { return 1; }
  bool needsAddrTouches() const final { return true; }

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
  // The top of an index at one position of the database, MaxTopDepth rows of it.
  // Aligned for the reference count atomic_intrusive_ptr keeps in the low bits of the pointer
  struct alignas(512) CTopList {
    BaseBlob<256> Stamp;
    std::vector<std::pair<BC::Script::CAddress, CAddrValue>> Rows;

    mutable std::atomic<uintptr_t> Refs_{0};
    uintptr_t ref_fetch_add(uintptr_t count) const { return Refs_.fetch_add(count); }
    uintptr_t ref_fetch_sub(uintptr_t count) const { return Refs_.fetch_sub(count); }
  };

  // Every query of the engine folds all that is in memory into the answer, whatever the page: the
  // list is made once a block. While a request makes it the others take the one before it
  struct CTopCache {
    std::string Index;
    atomic_intrusive_ptr<CTopList> Current{};
    std::atomic<bool> Updating = false;
  };

  CTopCache TopCaches_[3] = {{"balance"}, {"tx_count"}, {"total_received"}};

  // Null without the index, or when the disk could not be read
  intrusive_ptr<CTopList> topList(CTopCache &cache);

  // The deltas of one block, a delta per address touch; the sink is the live era or a segment
  // layer under construction
  template<dbengine::KvMergeSink<BC::Script::CAddress, CAddrValue> CSink> void walkBlock(const CBlockRef &ref, CSink &sink);
  // The layer of a batch, built by a wave; the database is not touched
  std::unique_ptr<dbengine::CKvSegmentLayers<BC::Script::CAddress>> buildSegmentLayer(CBlockBatch batch, CParallelRunner &runner);
};

}
}
