#include "addrHistoryDb.h"
#include "storage.h"
#include "archive.h"

#include "thirdparty/ankerl/unordered_dense.h"

namespace BC {
namespace DB {

template<typename CItem>
bool CAddrHistoryDb<CItem>::queryAddrHistory(const BC::Script::CAddress &address,
                                             uint64_t offset,
                                             uint64_t limit,
                                             bool ascending,
                                             BlockInMemoryIndex &blockIndex,
                                             BlockDatabase &blockDb,
                                             CQueryAddrHistory &result)
{
  result.Items.clear();
  result.TotalTxCount = 0;

  // The length of the history arrives with any range read; a probe read of the first element gets
  // it before the position of the page can be computed. One guard for both reads: the length and the
  // page are of the same history
  const dbengine::CKvGuard<BC::Script::CAddress> guard = this->Engine_.guard();
  xmstream data;
  size_t total = 0;
  if (!this->query(guard, address, 0, 1, data, &total))
    return false;
  result.TotalTxCount = total;
  if (offset >= total || !limit)
    return true;

  const uint64_t count = std::min<uint64_t>(limit, total - offset);
  const uint64_t from = ascending ? offset : total - offset - count;
  // The balance before an element is that of the one below it: a page that does not start the
  // history reads one element more
  const size_t below = from ? 1 : 0;
  data.reset();
  if (!this->query(guard, address, from - below, count + below, data, &total))
    return false;
  if (data.sizeOf() != (count + below) * sizeof(CItem)) {
    LOG_F(ERROR, "%s: a history of %zu transactions has a hole", this->name().c_str(), total);
    return false;
  }
  const CItem *items = data.template data<const CItem>();

  std::vector<CTxInfo> rows;
  if constexpr (ByTxInfo) {
    std::vector<uint64_t> txNums(count);
    for (size_t i = 0; i < count; i++)
      txNums[i] = items[below + i].txNum();
    if (!blockDb.txInfo().read(txNums, rows))
      return false;
    // The blocks of a page lie all over the memory: asked for together, they are waited for once
    for (const CTxInfo &row: rows) {
      if (const BC::Common::BlockIndex *index = blockIndex.indexByHeight(row.Height)) {
        dbengine::kvPrefetch(&index->Header);
        dbengine::kvPrefetch(&index->FirstTxNum);
      }
    }
  }

  result.Items.resize(count);
  for (size_t i = 0; i < count; i++) {
    const size_t k = below + i;
    const CItem &item = items[k];
    CAddrHistoryTx &tx = result.Items[ascending ? i : count - 1 - i];
    if constexpr (ByTxInfo) {
      tx.TxId = rows[i].TxId;
      tx.Height = rows[i].Height;
      tx.Coinbase = rows[i].TxIndex == 0;
      tx.TxInfo = rows[i];
      tx.Index = blockByTxInfo(blockIndex, item.txNum(), rows[i]);
    } else {
      tx.TxId = item.TxId;
      tx.Height = item.Height;
      tx.Coinbase = item.Coinbase;
      tx.Index = blockIndex.indexByHeight(item.Height);
    }
    tx.Direction = item.direction();
    tx.Before = k ? items[k - 1].Aggregate : BC::Proto::BalanceType{};
    tx.After = item.Aggregate;
  }
  return true;
}

template<typename CItem>
bool CAddrHistoryDb<CItem>::initializeImpl(config4cpp::Configuration*)
{
  return true;
}

template<typename CItem>
template<dbengine::KvArraySink<BC::Script::CAddress, CItem> CSink>
void CAddrHistoryDb<CItem>::walkBlock(const CBlockRef &ref, CSink &sink)
{
  // A transaction gives an address exactly one element, its delta already folded; a zero net
  // change (self-send) still gives one
  CItem item;
  for (const CAddrTouch &touch: ref.AddrTouches) {
    const EAddrTxDirection direction = !touch.InCount ? EAddrTxDirection::In
      : touch.OutCount == ref.Block->Vtx[touch.TxIndex].TxOut.size() ? EAddrTxDirection::Self
      : EAddrTxDirection::Out;
    item.setTx(ref, touch.TxIndex, direction);
    // The delta; the tail folds it into the running balance
    item.Aggregate = touch.Received - touch.Sent;
    sink.append(touch.Address, item);
  }
}

template<typename CItem>
std::unique_ptr<dbengine::CKvSegmentLayers<BC::Script::CAddress>> CAddrHistoryDb<CItem>::buildSegmentLayer(CBlockBatch batch, CParallelRunner &runner)
{
  return this->buildSegmentLayers(runner, batch.size(), AddrPrefixSkipBits,
                                  [batch](size_t i) { return batch[i].AddrTouches.size(); },
                                  [this, batch](size_t i, auto &sink) { walkBlock(batch[i], sink); });
}

template<typename CItem>
void CAddrHistoryDb<CItem>::connect(CBlockBatch batch, BlockInMemoryIndex&, BlockDatabase&)
{
  if (segmentBatch(batch) && this->SegmentRunner_) {
    auto layers = buildSegmentLayer(batch, *this->SegmentRunner_);
    this->commitSegment(*layers, batch.back().Index->Header.GetHash());
    return;
  }

  dbengine::CKvWriter<BC::Script::CAddress> writer = this->liveWriter();
  // Two passes: a tail is allocated once at its final length, so the window ends up holding
  // exactly what these blocks add
  KeyIds_.clear();
  KeyById_.clear();
  Counts_.clear();
  Touches_.clear();
  CLiveSink sink{*this};
  for (const CBlockRef &ref: batch)
    walkBlock(ref, sink);

  // Pass two: every tail at its final length, then the elements poured into them
  std::vector<CTailWriter> &cursors = Cursors_;
  cursors.clear();
  cursors.resize(KeyById_.size());
  for (size_t i = 0; i < KeyById_.size(); i++)
    cursors[i] = this->allocTail(writer, KeyById_[i], Counts_[i]);

  for (const CTouch &touch: Touches_)
    cursors[touch.KeyId].append(touch.Item);
  this->commit(writer, batch.back().Index->Header.GetHash());
}

template<typename CItem>
void CAddrHistoryDb<CItem>::disconnect(const BC::Common::BlockIndex *index,
                                   const BC::Proto::CBlock &block,
                                   const BC::Proto::CBlockLinkedOutputs &linkedOutputs,
                                   const BC::Proto::CBlockValidationData&,
                                   BlockInMemoryIndex&,
                                   BlockDatabase&)
{
  dbengine::CKvWriter<BC::Script::CAddress> writer = this->liveWriter();
  // Nothing to undo, but the position still moves off this block
  if (block.Vtx.empty()) {
    this->commit(writer, index->Header.HashPrevBlock);
    return;
  }

  std::unordered_map<BC::Script::CAddress, size_t> txMap;

  // The same walk as the connect, so the counts it undoes are the ones it made
  // The record of an output, made on the spot; none for an output that is not a utxo
  xmstream outputRecord;
  auto outputInfoOf = [&outputRecord](const auto &tx, size_t outIndex) -> const BC::Script::CUnspentOutputInfo* {
    outputRecord.reset();
    return BC::Script::appendOutputData(tx, outIndex, outputRecord) ? outputRecord.data<BC::Script::CUnspentOutputInfo>() : nullptr;
  };

  // Coinbase
  {
    const auto &coinbaseTx = block.Vtx[0];
    std::unordered_set<BC::Script::CAddress> affectedAddresses;
    BC::Script::CAddress address;
    for (size_t j = 0; j < coinbaseTx.TxOut.size(); j++) {
      const BC::Script::CUnspentOutputInfo *outputInfo = outputInfoOf(coinbaseTx, j);
      if (outputInfo && BC::Script::extractAddress(*outputInfo, address)) {
        if (affectedAddresses.insert(address).second)
          txMap[address]++;
      }
    }
  }

  // Other transactions
  assert(linkedOutputs.Tx.size() == block.Vtx.size());

  for (size_t i = 1; i < block.Vtx.size(); i++) {
    std::unordered_set<BC::Script::CAddress> affectedAddresses;
    const auto &tx = block.Vtx[i];
    const auto &linkedTx = linkedOutputs.Tx[i];

    assert(linkedTx.TxIn.size() == tx.TxIn.size());

    BC::Script::CAddress address;
    for (size_t j = 0; j < tx.TxIn.size(); j++) {
      const auto &linkedTxin = linkedTx.TxIn[j];
      assert(linkedTxin.size() >= sizeof(BC::Script::CUnspentOutputInfo));

      BC::Script::CUnspentOutputInfo *outputInfo = (BC::Script::CUnspentOutputInfo*)linkedTxin.data();
      if (BC::Script::extractAddress(*outputInfo, address) && affectedAddresses.insert(address).second)
        txMap[address]++;
    }

    for (size_t j = 0; j < tx.TxOut.size(); j++) {
      const BC::Script::CUnspentOutputInfo *outputInfo = outputInfoOf(tx, j);
      if (outputInfo && BC::Script::extractAddress(*outputInfo, address)) {
        if (affectedAddresses.insert(address).second)
          txMap[address]++;
      }
    }
  }

  for (const auto &addr: txMap)
    this->truncate(writer, addr.first, addr.second);
  this->commit(writer, index->Header.HashPrevBlock);
}

template class CAddrHistoryDb<CAddrHistoryRef>;
template class CAddrHistoryDb<CAddrHistoryValue>;

}
}
