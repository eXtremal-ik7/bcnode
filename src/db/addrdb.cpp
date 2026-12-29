// Copyright (c) 2026 Ivan K.
// Copyright (c) 2026 The BCNode developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include "addrdb.h"
#include "storage.h"

#include "thirdparty/ankerl/unordered_dense.h"

namespace BC {
namespace DB {

// Net per-block delta for each affected address; connect merges it as is,
// disconnect merges it negated
static void buildBlockDelta(const BC::Proto::CBlock &block,
                            const BC::Proto::CBlockLinkedOutputs &linkedOutputs,
                            const BC::Proto::CBlockValidationData &validationData,
                            ankerl::unordered_dense::map<BC::Script::CAddress, CAddrValue> &deltaMap)
{
  const bool coinbaseRepeat = validationData.CoinbaseRepeat;
  // The record of an output, made on the spot; none for an output that is not a utxo
  xmstream outputRecord;
  auto outputInfoOf = [&outputRecord](const auto &tx, size_t outIndex) -> const BC::Script::CUnspentOutputInfo* {
    outputRecord.reset();
    return BC::Script::appendOutputData(tx, outIndex, outputRecord) ? outputRecord.data<BC::Script::CUnspentOutputInfo>() : nullptr;
  };

  // Coinbase
  {
    const auto &coinbaseTx = block.Vtx[0];
    ankerl::unordered_dense::set<BC::Script::CAddress> affectedAddresses;
    BC::Script::CAddress address;
    for (size_t j = 0; j < coinbaseTx.TxOut.size(); j++) {
      const BC::Script::CUnspentOutputInfo *outputInfo = outputInfoOf(coinbaseTx, j);
      if (outputInfo && BC::Script::extractAddress(*outputInfo, address)) {
        CAddrValue &delta = deltaMap[address];
        // A BIP30 repeat pays no one twice: its outputs replace the twin's coins
        // with identical ones, and only one of the two can ever be spent. The
        // transaction is counted, the money and the outputs are not - otherwise
        // the balance and the utxo count of the address stay above what the utxo
        // set holds forever
        if (!coinbaseRepeat) {
          delta.Received += unsignedAmount(outputInfo->Value);
          delta.Mined += unsignedAmount(outputInfo->Value);
          delta.TxOutCount++;
        }
        if (affectedAddresses.insert(address).second) {
          delta.TxCount++;
          delta.MinedTxCount++;
        }
      }
    }
  }

  // Other transactions
  assert(linkedOutputs.Tx.size() == block.Vtx.size());

  for (size_t i = 1; i < block.Vtx.size(); i++) {
    ankerl::unordered_dense::set<BC::Script::CAddress> affectedAddresses;
    const auto &tx = block.Vtx[i];
    const auto &linkedTx = linkedOutputs.Tx[i];

    assert(linkedTx.TxIn.size() == tx.TxIn.size());

    BC::Script::CAddress address;
    for (size_t j = 0; j < tx.TxIn.size(); j++) {
      const auto &linkedTxin = linkedTx.TxIn[j];
      assert(linkedTxin.size() >= sizeof(BC::Script::CUnspentOutputInfo));

      const BC::Script::CUnspentOutputInfo *outputInfo = (const BC::Script::CUnspentOutputInfo*)linkedTxin.data();
      if (BC::Script::extractAddress(*outputInfo, address)) {
        CAddrValue &delta = deltaMap[address];
        delta.Sent += unsignedAmount(outputInfo->Value);
        delta.TxInCount++;
        if (affectedAddresses.insert(address).second)
          delta.TxCount++;
      }
    }

    for (size_t j = 0; j < tx.TxOut.size(); j++) {
      const BC::Script::CUnspentOutputInfo *outputInfo = outputInfoOf(tx, j);
      if (outputInfo && BC::Script::extractAddress(*outputInfo, address)) {
        CAddrValue &delta = deltaMap[address];
        delta.Received += unsignedAmount(outputInfo->Value);
        delta.TxOutCount++;
        if (affectedAddresses.insert(address).second)
          delta.TxCount++;
      }
    }
  }
}

bool AddrDb::queryAddr(const BC::Script::CAddress &address, CAddrValue &result)
{
  return this->find(address, result);
}

bool AddrDb::queryTop(const std::string &index, size_t offset, size_t limit,
                      std::vector<std::pair<BC::Script::CAddress, CAddrValue>> &result)
{
  assert(limit <= MaxTopDepth && offset <= MaxTopDepth - limit);
  for (CTopCache &cache: TopCaches_) {
    if (cache.Index != index)
      continue;
    intrusive_ptr<CTopList> list = topList(cache);
    if (!list.get())
      return false;
    const auto &rows = list.get()->Rows;
    const size_t begin = std::min(offset, rows.size());
    const size_t end = std::min(offset + limit, rows.size());
    result.assign(rows.begin() + begin, rows.begin() + end);
    return true;
  }
  return false;
}

intrusive_ptr<AddrDb::CTopList> AddrDb::topList(CTopCache &cache)
{
  intrusive_ptr<CTopList> list(cache.Current);
  if (list.get() && list.get()->Stamp == this->publishedStamp())
    return list;

  // Only the very first list has nothing before it: each request makes its own then
  const bool updating = !cache.Updating.exchange(true, std::memory_order_acquire);
  if (!updating && list.get())
    return list;

  // Another request may have made it between the two checks above
  list = cache.Current;
  if (!list.get() || list.get()->Stamp != this->publishedStamp()) {
    list = new CTopList;
    if (!this->top(cache.Index, 0, MaxTopDepth, list.get()->Rows, &list.get()->Stamp))
      list = nullptr;
    else if (updating)
      cache.Current.reset(list.get());
  }
  if (updating)
    cache.Updating.store(false, std::memory_order_release);
  return list;
}

template<dbengine::KvMergeSink<BC::Script::CAddress, CAddrValue> CSink>
void AddrDb::walkBlock(const CBlockRef &ref, CSink &sink)
{
  for (const CAddrTouch &touch: ref.AddrTouches) {
    CAddrValue delta;
    delta.Received += touch.Received;
    delta.Sent += touch.Sent;
    delta.TxCount = 1;
    delta.TxInCount = touch.InCount;
    delta.TxOutCount = touch.OutCount;
    // The coinbase
    if (touch.TxIndex == 0) {
      delta.Mined += touch.Received;
      delta.MinedTxCount = 1;
    }
    sink.merge(touch.Address, delta);
  }
}

std::unique_ptr<dbengine::CKvSegmentLayers<BC::Script::CAddress>> AddrDb::buildSegmentLayer(CBlockBatch batch, CParallelRunner &runner)
{
  return this->buildSegmentLayers(runner, batch.size(), AddrPrefixSkipBits,
                                  [batch](size_t i) { return batch[i].AddrTouches.size(); },
                                  [this, batch](size_t i, auto &sink) { walkBlock(batch[i], sink); });
}

namespace {
// merge() of the live era as a sink of the walk
struct CAddrLiveSink {
  AddrDb &Db;
  dbengine::CKvWriter<BC::Script::CAddress> &Writer;
  void merge(const BC::Script::CAddress &address, const CAddrValue &delta) { Db.merge(Writer, address, delta); }
};
}

void AddrDb::connect(CBlockBatch batch, BlockInMemoryIndex&, BlockDatabase&)
{
  if (segmentBatch(batch) && SegmentRunner_) {
    auto layers = buildSegmentLayer(batch, *SegmentRunner_);
    commitSegment(*layers, batch.back().Index->Header.GetHash());
    return;
  }

  dbengine::CKvWriter<BC::Script::CAddress> writer = liveWriter();
  CAddrLiveSink sink{*this, writer};
  for (const CBlockRef &ref: batch)
    walkBlock(ref, sink);
  commit(writer, batch.back().Index->Header.GetHash());
}

void AddrDb::disconnect(const BC::Common::BlockIndex *index,
                            const BC::Proto::CBlock &block,
                            const BC::Proto::CBlockLinkedOutputs &linkedOutputs,
                            const BC::Proto::CBlockValidationData &validationData,
                            BlockInMemoryIndex&,
                            BlockDatabase&)
{
  dbengine::CKvWriter<BC::Script::CAddress> writer = liveWriter();
  // Nothing to undo, but the position still moves off this block
  if (block.Vtx.empty()) {
    commit(writer, index->Header.HashPrevBlock);
    return;
  }

  ankerl::unordered_dense::map<BC::Script::CAddress, CAddrValue> deltaMap;
  buildBlockDelta(block, linkedOutputs, validationData, deltaMap);

  for (auto &addr: deltaMap) {
    addr.second.negate();
    this->merge(writer, addr.first, addr.second);
  }
  commit(writer, index->Header.HashPrevBlock);
}

}
}
