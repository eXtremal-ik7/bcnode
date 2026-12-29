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

// What addrhistorydb stores: the transaction by its number in txinfo
#pragma pack(push, 1)
struct CAddrHistoryRef {
  // The direction in the two bits above the number
  CTxNum Tx;
  // The running balance maintained by CKvArrayBase: the balance right after this transaction
  BC::Proto::BalanceType Aggregate;

  void setTx(const CBlockRef &ref, uint32_t txIndex, EAddrTxDirection direction) {
    Tx = CTxNum((ref.Index->FirstTxNum.load(std::memory_order_relaxed) + txIndex) | static_cast<uint64_t>(direction) << CTxNum::Bits);
  }
  uint64_t txNum() const { return Tx.get() & ((1ull << CTxNum::Bits) - 1); }
  EAddrTxDirection direction() const { return static_cast<EAddrTxDirection>(Tx.get() >> CTxNum::Bits); }
};

// What addrhistorydb.denorm stores: everything the reply takes, three times the size and no read of
// txinfo
struct CAddrHistoryValue {
  uint32_t Height : 29;
  uint32_t Coinbase : 1;
  uint32_t Direction : 2;
  BC::Proto::TxHashTy TxId;
  BC::Proto::BalanceType Aggregate;

  void setTx(const CBlockRef &ref, uint32_t txIndex, EAddrTxDirection direction) {
    Height = ref.Index->Height;
    Coinbase = txIndex == 0;
    Direction = static_cast<uint32_t>(direction);
    TxId = ref.ValidationData->TxIds[txIndex];
  }
  EAddrTxDirection direction() const { return static_cast<EAddrTxDirection>(Direction); }
};
#pragma pack(pop)

static_assert(sizeof(CAddrHistoryRef) == sizeof(CTxNum) + sizeof(BC::Proto::BalanceType));
static_assert(sizeof(CAddrHistoryValue) == sizeof(uint32_t) + sizeof(BC::Proto::TxHashTy) + sizeof(BC::Proto::BalanceType));

template<typename CItem>
class CAddrHistoryDb :
  public CChainDb<dbengine::CKvArrayBase<BC::Script::CAddress, CItem>>,
  public IAddrHistoryDb {

public:
  static constexpr bool ByTxInfo = std::is_same_v<CItem, CAddrHistoryRef>;
  using typename dbengine::CKvArrayBase<BC::Script::CAddress, CItem>::CTailWriter;

  CAddrHistoryDb() : CChainDb<dbengine::CKvArrayBase<BC::Script::CAddress, CItem>>(ByTxInfo ? "addrhistorydb" : "addrhistorydb.denorm", 64) {}
  virtual ~CAddrHistoryDb() {}

  void *interface(int interface) {
    switch (interface) {
      case EIQueryAddrHistory : return static_cast<IAddrHistoryDb*>(this);
      default: return nullptr;
    }
  }

  bool queryAddrHistory(const BC::Script::CAddress &address,
                        uint64_t offset,
                        uint64_t limit,
                        bool ascending,
                        BlockInMemoryIndex &blockIndex,
                        BlockDatabase &blockDb,
                        CQueryAddrHistory &result) final;

  uint32_t version() final { return 1; }
  bool needsAddrTouches() const final { return true; }
  bool needsTxInfo() const final { return ByTxInfo; }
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
  template<dbengine::KvArraySink<BC::Script::CAddress, CItem> CSink> void walkBlock(const CBlockRef &ref, CSink &sink);
  // The layer of a batch, built by a wave; the database is not touched
  std::unique_ptr<dbengine::CKvSegmentLayers<BC::Script::CAddress>> buildSegmentLayer(CBlockBatch batch, CParallelRunner &runner);

  struct CTouch {
    uint32_t KeyId;
    CItem Item;
  };

  // The live era takes the tail of an address whole, so the elements of a connect are collected
  // first: addresses interned into numbers, one hash lookup per element
  struct CLiveSink {
    CAddrHistoryDb &Db;
    void append(const BC::Script::CAddress &address, const CItem &item) {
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

using AddrHistoryDb = CAddrHistoryDb<CAddrHistoryRef>;
using AddrHistoryDenormDb = CAddrHistoryDb<CAddrHistoryValue>;

}
}
