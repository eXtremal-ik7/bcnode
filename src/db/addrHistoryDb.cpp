#include "addrHistoryDb.h"
#include "storage.h"
#include "archive.h"

#include "thirdparty/ankerl/unordered_dense.h"

namespace BC {
namespace DB {

bool AddrHistoryDb::queryAddrHistory(const BC::Script::CAddress &address, size_t from, size_t count, CQueryAddrHistory &result)
{
  xmstream data;
  size_t totalTxCount;
  if (this->query(address, from, count, data, &totalTxCount) && data.sizeOf() % sizeof(CAddrHistoryItem) == 0) {
    const CAddrHistoryItem *p = (const CAddrHistoryItem*)data.data();
    size_t itemsNum = data.sizeOf() / sizeof(CAddrHistoryItem);
    result.Items.assign(p, p + itemsNum);
    result.TotalTxCount = totalTxCount;
    return true;
  }

  return false;
}

bool AddrHistoryDb::initializeImpl(config4cpp::Configuration*)
{
  return true;
}

template<dbengine::KvArraySink<BC::Script::CAddress, CAddrHistoryItem> CSink>
void AddrHistoryDb::walkBlock(const CBlockRef &ref, CSink &sink)
{
  const BC::Proto::CBlockValidationData &validationData = *ref.ValidationData;
  assert(validationData.TxLayout.size() == ref.Block->Vtx.size());

  // A transaction gives an address exactly one element, its delta already folded; a zero net
  // change (self-send) still gives one
  CAddrHistoryItem item;
  item.Height = ref.Index->Height;
  for (const CAddrTouch &touch: ref.AddrTouches) {
    item.TxIndex = touch.TxIndex;
    item.TxSpan = validationData.TxLayout[touch.TxIndex];
    // The delta; the tail folds it into the running balance
    item.Aggregate = touch.Received - touch.Sent;
    sink.append(touch.Address, item);
  }
}

std::unique_ptr<dbengine::CKvSegmentLayers<BC::Script::CAddress>> AddrHistoryDb::buildSegmentLayer(CBlockBatch batch, CParallelRunner &runner)
{
  return this->buildSegmentLayers(runner, batch.size(), AddrPrefixSkipBits,
                                  [batch](size_t i) { return batch[i].AddrTouches.size(); },
                                  [this, batch](size_t i, auto &sink) { walkBlock(batch[i], sink); });
}

void AddrHistoryDb::connect(CBlockBatch batch, BlockInMemoryIndex&, BlockDatabase&)
{
  if (segmentBatch(batch) && SegmentRunner_) {
    auto layers = buildSegmentLayer(batch, *SegmentRunner_);
    commitSegment(*layers, batch.back().Index->Header.GetHash());
    return;
  }

  dbengine::CKvWriter<BC::Script::CAddress> writer = liveWriter();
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
  commit(writer, batch.back().Index->Header.GetHash());
}

void AddrHistoryDb::disconnect(const BC::Common::BlockIndex *index,
                                   const BC::Proto::CBlock &block,
                                   const BC::Proto::CBlockLinkedOutputs &linkedOutputs,
                                   const BC::Proto::CBlockValidationData&,
                                   BlockInMemoryIndex&,
                                   BlockDatabase&)
{
  dbengine::CKvWriter<BC::Script::CAddress> writer = liveWriter();
  // Nothing to undo, but the position still moves off this block
  if (block.Vtx.empty()) {
    commit(writer, index->Header.HashPrevBlock);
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
  commit(writer, index->Header.HashPrevBlock);
}

}
}
