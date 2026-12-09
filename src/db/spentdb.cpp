// Copyright (c) 2020 Ivan K.
// Copyright (c) 2020 The BCNode developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include "spentdb.h"
#include "config4cpp/Configuration.h"

namespace BC {
namespace DB {

bool SpentDb::querySpent(const BC::Proto::TxHashTy &txid, uint32_t index, CQuerySpentResult &result)
{
  COutpointKey key;
  key.Tx = txid;
  key.Index = index;

  result.Found = false;
  this->find(key, [&result](const void *data, size_t size) {
    // A record of another width belongs to a database built by another
    // version: report the output as unspent rather than decode garbage
    if (size != sizeof(CSpentValue))
      return;
    // the record is the struct byte for byte, but a blob member makes the type
    // non-trivially-copyable for the compiler
    memcpy(static_cast<void*>(&result.Value), data, sizeof(CSpentValue));
    result.Found = true;
  });

  return true;
}

bool SpentDb::querySpentOutputs(const BC::Proto::TxHashTy &txid, uint32_t count, std::vector<CQuerySpentResult> &result)
{
  result.clear();
  result.resize(count);
  for (uint32_t i = 0; i < count; i++)
    querySpent(txid, i, result[i]);

  return true;
}

bool SpentDb::initializeImpl(config4cpp::Configuration*)
{
  return true;
}

template<dbengine::KvSink<COutpointKey> CSink>
void SpentDb::walkBlock(const CBlockRef &ref, CSink &sink)
{
  const BC::Proto::CBlock &block = *ref.Block;
  const BC::Proto::CBlockValidationData &validationData = *ref.ValidationData;
  assert(validationData.TxIds.size() == block.Vtx.size());
  COutpointKey key;
  CSpentValue value;
  value.Height = ref.Index->Height;

  // vtx[0] is the coinbase and spends nothing. A pair inside one block or one segment gets its
  // mark like any other spend: the utxo db ends up without the output, which was still created
  // and still spent, and this database is the only place that says so
  for (size_t i = 1, ie = block.Vtx.size(); i != ie; i++) {
    const auto &tx = block.Vtx[i];
    value.SpentBy = validationData.TxIds[i];
    for (size_t j = 0, je = tx.TxIn.size(); j != je; j++) {
      key.Tx = tx.TxIn[j].PreviousOutputHash;
      key.Index = tx.TxIn[j].PreviousOutputIndex;
      value.InputIndex = static_cast<uint32_t>(j);
      // An outpoint is spent once on the chain this database follows, so
      // nothing below can hold a mark for it. The exception is a BIP30 twin
      // re-spent and reorged away inside one window, which would leave the
      // stale mark of the first spend on disk: reachable only below the BIP30
      // activation, and not worth a read on the write path
      sink.putNew(key, &value, sizeof(value));
    }
  }
}

std::unique_ptr<dbengine::CKvSegmentLayers<COutpointKey>> SpentDb::buildSegmentLayer(CBlockBatch batch, CParallelRunner &runner)
{
  return SegmentWrites_.build(runner, batch.size(), engineShardsNum(), engineShardByPrefix(),
                              [batch](size_t i) { return walkWeight(batch[i]); },
                              [this, batch](size_t i, auto &sink) { walkBlock(batch[i], sink); });
}

void SpentDb::connect(CBlockBatch batch, BlockInMemoryIndex&, BlockDatabase&)
{
  if (segmentBatch(batch) && SegmentRunner_) {
    auto layers = buildSegmentLayer(batch, *SegmentRunner_);
    commitSegment(*layers, batch.back().Index->Header.GetHash());
    return;
  }

  dbengine::CKvWriter<COutpointKey> writer = liveWriter();
  for (const CBlockRef &ref: batch)
    walkBlock(ref, writer);
  commit(writer, batch.back().Index->Header.GetHash());
}

void SpentDb::disconnect(const BC::Common::BlockIndex *index,
                             const BC::Proto::CBlock &block,
                             const BC::Proto::CBlockLinkedOutputs&,
                             const BC::Proto::CBlockValidationData&,
                             BlockInMemoryIndex&,
                             BlockDatabase&)
{
  dbengine::CKvWriter<COutpointKey> writer = liveWriter();
  COutpointKey key;

  // Only the marks this block wrote go away. Its own outputs cannot be spent
  // while it is being disconnected - whoever spent them was disconnected first
  for (size_t i = 1, ie = block.Vtx.size(); i != ie; i++) {
    const auto &tx = block.Vtx[i];
    for (size_t j = 0, je = tx.TxIn.size(); j != je; j++) {
      key.Tx = tx.TxIn[j].PreviousOutputHash;
      key.Index = tx.TxIn[j].PreviousOutputIndex;
      writer.erase(key);
    }
  }
  commit(writer, index->Header.HashPrevBlock);
}

}
}
