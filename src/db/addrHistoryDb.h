// Copyright (c) 2020 Ivan K.
// Copyright (c) 2020 The BCNode developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#pragma once

#include "BC/script.h"
#include "db/common.h"
#include "db/queries.h"
#include "db/chaindb.h"
#include "dbengine/kvarray.h"

#include "thirdparty/ankerl/unordered_dense.h"

namespace BC {
namespace DB {

class AddrHistoryDb :
  public CChainDb<dbengine::CKvArrayBase<BC::Script::CAddress, CAddrHistoryItem>>,
  public IAddrHistoryDb {

public:
  AddrHistoryDb() : CChainDb<dbengine::CKvArrayBase<BC::Script::CAddress, CAddrHistoryItem>>("addrhistorydb", 64) {}
  virtual ~AddrHistoryDb() {}

  void *interface(int interface) {
    switch (interface) {
      case EIQueryAddrHistory : return static_cast<IAddrHistoryDb*>(this);
      default: return nullptr;
    }
  }

  bool queryAddrHistory(const BC::Script::CAddress &address, size_t from, size_t count, CQueryAddrHistory &result) final;

  uint32_t version() final { return 1; }
  bool needsAddrTouches() const final { return true; }
  bool needsTxInfo() const final { return true; }
  bool initializeImpl(config4cpp::Configuration *cfg);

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
  // The elements of one block, one per address touch; the sink is the live era or a segment
  // layer under construction
  template<dbengine::KvArraySink<BC::Script::CAddress, CAddrHistoryItem> CSink> void walkBlock(const CBlockRef &ref, CSink &sink);
  // The layer of a batch, built by a wave; the database is not touched
  std::unique_ptr<dbengine::CKvSegmentLayers<BC::Script::CAddress>> buildSegmentLayer(CBlockBatch batch, CParallelRunner &runner);

  struct CTouch {
    uint32_t KeyId;
    CAddrHistoryItem Item;
  };

  // The live era takes the tail of an address whole, so the elements of a connect are collected
  // first: addresses interned into numbers, one hash lookup per element
  struct CLiveSink {
    AddrHistoryDb &Db;
    void append(const BC::Script::CAddress &address, const CAddrHistoryItem &item) {
      auto [it, inserted] = Db.KeyIds_.try_emplace(address, static_cast<uint32_t>(Db.KeyById_.size()));
      if (inserted) {
        Db.KeyById_.push_back(address);
        Db.Counts_.push_back(0);
      }
      Db.Counts_[it->second]++;
      Db.Touches_.push_back(CTouch{it->second, item});
    }
  };

  // The scratch of one connect, kept between calls: the database is mutated by
  // one thread, so clearing beats rebuilding
  ankerl::unordered_dense::map<BC::Script::CAddress, uint32_t> KeyIds_;
  std::vector<BC::Script::CAddress> KeyById_;
  std::vector<uint32_t> Counts_;
  std::vector<CTouch> Touches_;
  std::vector<CTailWriter> Cursors_;
};

}
}
