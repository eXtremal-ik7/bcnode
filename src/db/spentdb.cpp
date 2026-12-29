// Copyright (c) 2020 Ivan K.
// Copyright (c) 2020 The BCNode developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include "spentdb.h"
#include "config4cpp/Configuration.h"

namespace BC {
namespace DB {

template<typename CValue>
bool CSpentDb<CValue>::querySpentOutputs(const BC::Proto::TxHashTy &txid,
                                         uint32_t count,
                                         BlockDatabase &blockDb,
                                         std::vector<CQuerySpentResult> &result)
{
  result.clear();
  result.resize(count);
  // The spenders whose rows are to be read, and the outputs they took
  std::vector<uint64_t> txNums;
  std::vector<uint32_t> outputs;

  std::vector<COutpointKey> keys(count);
  for (uint32_t i = 0; i < count; i++) {
    keys[i].Tx = txid;
    keys[i].Index = i;
  }

  bool recordsValid = true;
  const bool runRead = this->findRun(keys, sizeof(txid), [&](const COutpointKey &key, const void *data, size_t size) {
    // A record of another width belongs to a database built by another version
    if (size != sizeof(CValue)) {
      recordsValid = false;
      return;
    }
    if (key.Index >= count)
      return;
    // the record is the struct byte for byte, but a blob member makes the type
    // non-trivially-copyable for the compiler
    CValue value;
    memcpy(static_cast<void*>(&value), data, sizeof(value));
    if constexpr (ByTxInfo) {
      result[key.Index].Value.InputIndex = value.InputIndex;
      txNums.push_back(value.SpentBy.get());
      outputs.push_back(key.Index);
    } else {
      result[key.Index].Value = value;
      result[key.Index].Found = true;
    }
  });

  if (!recordsValid)
    LOG_F(ERROR, "%s: a record of %s has a wrong size", this->name().c_str(), txid.getHexLE().c_str());
  if (!runRead || !recordsValid)
    return false;

  // The records are of one revision of the database, and the rows stay for good: the chain is not
  // asked, it may have moved since and would answer for some of the outputs only
  std::vector<CTxInfo> rows;
  if (!txNums.empty() && !blockDb.txInfo().read(txNums, rows))
    return false;
  for (size_t i = 0; i < rows.size(); i++) {
    CQuerySpentResult &spent = result[outputs[i]];
    spent.Value.SpentBy = rows[i].TxId;
    spent.Value.Height = rows[i].Height;
    spent.Found = true;
  }

  return true;
}

template<typename CValue>
bool CSpentDb<CValue>::initializeImpl(config4cpp::Configuration*)
{
  return true;
}

template<typename CValue>
void CSpentDb<CValue>::columnFamilyOptions(const std::string&, rocksdb::ColumnFamilyOptions &options, const std::shared_ptr<rocksdb::Cache> &blockCache)
{
  // Capped and not fixed: the service keys of the shard lie here too, and they are shorter
  options.prefix_extractor.reset(rocksdb::NewCappedPrefixTransform(sizeof(BC::Proto::TxHashTy)));
  options.memtable_whole_key_filtering = false;
  rocksdb::BlockBasedTableOptions tableOptions;
  tableOptions.block_cache = blockCache;
  tableOptions.filter_policy.reset(rocksdb::NewBloomFilterPolicy(10));
  tableOptions.whole_key_filtering = false;
  options.table_factory.reset(rocksdb::NewBlockBasedTableFactory(tableOptions));
}

template<typename CValue>
template<dbengine::KvSink<COutpointKey> CSink>
void CSpentDb<CValue>::walkBlock(const CBlockRef &ref, CSink &sink)
{
  const BC::Proto::CBlock &block = *ref.Block;
  const BC::Proto::CBlockValidationData &validationData = *ref.ValidationData;
  assert(validationData.TxIds.size() == block.Vtx.size());
  COutpointKey key;
  CValue value;

  // vtx[0] is the coinbase and spends nothing. A pair inside one block or one segment gets its
  // mark like any other spend: the utxo db ends up without the output, which was still created
  // and still spent, and this database is the only place that says so
  for (size_t i = 1, ie = block.Vtx.size(); i != ie; i++) {
    const auto &tx = block.Vtx[i];
    if constexpr (ByTxInfo) {
      value.SpentBy = CTxNum(ref.Index->FirstTxNum.load(std::memory_order_relaxed) + i);
    } else {
      value.SpentBy = validationData.TxIds[i];
      value.Height = ref.Index->Height;
    }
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

template<typename CValue>
std::unique_ptr<dbengine::CKvSegmentLayers<COutpointKey>> CSpentDb<CValue>::buildSegmentLayer(CBlockBatch batch, CParallelRunner &runner)
{
  return SegmentWrites_.build(runner, batch.size(), engineShardsNum(), engineShardByPrefix(),
                              [batch](size_t i) { return walkWeight(batch[i]); },
                              [this, batch](size_t i, auto &sink) { walkBlock(batch[i], sink); });
}

template<typename CValue>
void CSpentDb<CValue>::connect(CBlockBatch batch, BlockInMemoryIndex&, BlockDatabase&)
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

template<typename CValue>
void CSpentDb<CValue>::disconnect(const BC::Common::BlockIndex *index,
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

template class CSpentDb<CSpentRef>;
template class CSpentDb<CSpentValue>;

}
}
