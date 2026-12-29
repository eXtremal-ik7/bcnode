// Copyright (c) 2020 Ivan K.
// Copyright (c) 2020 The BCNode developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include "db/queries.h"
#include "common/smallStream.h"

namespace BC {
namespace DB {

BC::Common::BlockIndex *blockByTxInfo(BlockInMemoryIndex &blockIndex, uint64_t txNum, const CTxInfo &txInfo)
{
  BC::Common::BlockIndex *index = blockIndex.indexByHeight(txInfo.Height);
  return index && index->FirstTxNum.load(std::memory_order_relaxed) + txInfo.TxIndex == txNum ? index : nullptr;
}

// Every input has its output there, but for the coinbase: it spends nothing
static bool inputsLinked(const CTxInfo &txInfo, const CQueryTransactionResult &result)
{
  return !txInfo.TxIndex || result.LinkedOutputs.TxIn.size() == result.Tx.TxIn.size();
}

// The place of a transaction lies inside the record of its block
static bool insideRecord(const CDataSpan32 &span, uint32_t recordSize)
{
  return static_cast<uint64_t>(span.Offset) + span.Size <= recordSize;
}

bool readTransactionAt(BC::Common::BlockIndex *index,
                       const CTxInfo &txInfo,
                       BlockDatabase &blockDb,
                       CQueryTransactionResult &result)
{
  result.Index = index;
  result.TxNum = txInfo.TxIndex;

  // Still in memory: the parsed block is there, no file read and no unserialize
  intrusive_ptr<BC::Common::CIndexCacheObject> serializedPtr(index->Serialized);
  if (serializedPtr.get()) {
    BC::Proto::CBlock *block = serializedPtr.get()->block();
    if (txInfo.TxIndex >= block->Vtx.size() || txInfo.TxIndex >= serializedPtr.get()->linkedOutputs().Tx.size()) {
      result.DataCorrupted = true;
      return false;
    }
    result.Tx = block->Vtx[txInfo.TxIndex];
    result.LinkedOutputs = serializedPtr.get()->linkedOutputs().Tx[txInfo.TxIndex];
    result.DataCorrupted = !inputsLinked(txInfo, result);
    return !result.DataCorrupted;
  }

  if (!index->indexStored() ||
      !insideRecord(txInfo.Tx, index->SerializedBlockSize) ||
      !insideRecord(txInfo.LinkedOutputs, index->LinkedOutputsSerializedSize)) {
    result.DataCorrupted = true;
    return false;
  }

  // Announced before the first read unless they are in memory, so the disk can serve both at once.
  // The 4 bytes are the length in front of the linked outputs of a block
  const uint32_t linkedOutputsOffset = index->LinkedOutputsFileOffset + txInfo.LinkedOutputs.Offset + 4;
  SmallStream<4096> linkedOutputs;
  void *linkedOutputsData = linkedOutputs.reserve(txInfo.LinkedOutputs.Size);
  const bool linkedOutputsRead = blockDb.linkedOutputsReader().readCached(index->LinkedOutputsFileNo, linkedOutputsOffset, linkedOutputsData, txInfo.LinkedOutputs.Size);
  if (!linkedOutputsRead)
    blockDb.linkedOutputsReader().prefetch(index->LinkedOutputsFileNo, linkedOutputsOffset, txInfo.LinkedOutputs.Size);

  // The 8 bytes are the magic and the length in front of every stored block
  SmallStream<16384> stream;
  if (!blockDb.blockReader().read(index->FileNo, index->FileOffset + txInfo.Tx.Offset + 8,
                                  stream.reserve(txInfo.Tx.Size), txInfo.Tx.Size)) {
    result.DataCorrupted = true;
    return false;
  }

  stream.seekSet(0);
  if (!BC::unserializeAndCheck(stream, result.Tx) || stream.remaining()) {
    result.DataCorrupted = true;
    return false;
  }

  if (!linkedOutputsRead &&
      !blockDb.linkedOutputsReader().read(index->LinkedOutputsFileNo, linkedOutputsOffset, linkedOutputsData, txInfo.LinkedOutputs.Size)) {
    result.DataCorrupted = true;
    return false;
  }

  linkedOutputs.seekSet(0);
  // The engine's own form, always in Bitcoin's encoding; see the writer in blockDataBase
  if (!BTC::unserializeAndCheck(linkedOutputs, result.LinkedOutputs) || linkedOutputs.remaining() ||
      !inputsLinked(txInfo, result)) {
    result.DataCorrupted = true;
    return false;
  }

  return true;
}

EStoredTxsResult readStoredTxs(const BC::Common::BlockIndex *index,
                               uint64_t offset,
                               uint64_t limit,
                               BlockDatabase &blockDb,
                               uint64_t &txCount,
                               std::vector<CStoredTx> &txs)
{
  txs.clear();
  const uint64_t firstTxNum = index->FirstTxNum.load(std::memory_order_acquire);
  if (firstTxNum == std::numeric_limits<uint64_t>::max())
    return EStoredTxsResult::NotNumbered;

  // Announced while the number of transactions is read. More rows than this is a rare page
  static constexpr uint64_t PrefetchRows = 128;
  blockDb.txInfo().prefetch(firstTxNum + offset, std::min(limit, PrefetchRows));

  // The linked outputs begin with it, in the same form for every coin; 9 bytes at most
  const uint32_t linkedOutputsBegin = index->LinkedOutputsFileOffset + 4;
  SmallStream<16> head;
  const uint32_t headSize = std::min<uint32_t>(index->LinkedOutputsSerializedSize, 9);
  if (!blockDb.linkedOutputsReader().read(index->LinkedOutputsFileNo, linkedOutputsBegin, head.reserve(headSize), headSize))
    return EStoredTxsResult::Corrupted;
  head.seekSet(0);
  BTC::unserializeVarSize(head, txCount);
  // No transaction takes less than a byte
  if (head.eof() || txCount > index->SerializedBlockSize)
    return EStoredTxsResult::Corrupted;
  if (offset >= txCount || !limit)
    return EStoredTxsResult::Done;

  std::vector<CTxInfo> rows(std::min(limit, txCount - offset));
  if (!blockDb.txInfo().read(firstTxNum + offset, rows.data(), rows.size()))
    return EStoredTxsResult::Corrupted;
  // A block the archive could not lay out has no places in its rows
  if (!rows.front().Tx.Size)
    return EStoredTxsResult::NotNumbered;

  // They lie one after another in both records: a read of each
  const CDataSpan32 firstTx = rows.front().Tx;
  const CDataSpan32 firstLinked = rows.front().LinkedOutputs;
  uint64_t txEnd = firstTx.Offset;
  uint64_t linkedEnd = firstLinked.Offset;
  for (size_t i = 0; i < rows.size(); i++) {
    const CTxInfo &row = rows[i];
    if (row.Height != index->Height || row.TxIndex != offset + i || row.Tx.Offset != txEnd || row.LinkedOutputs.Offset != linkedEnd)
      return EStoredTxsResult::Corrupted;
    txEnd += row.Tx.Size;
    linkedEnd += row.LinkedOutputs.Size;
  }
  if (txEnd > index->SerializedBlockSize || linkedEnd > index->LinkedOutputsSerializedSize)
    return EStoredTxsResult::Corrupted;

  const uint32_t txBytes = static_cast<uint32_t>(txEnd - firstTx.Offset);
  const uint32_t linkedBytes = static_cast<uint32_t>(linkedEnd - firstLinked.Offset);
  blockDb.linkedOutputsReader().prefetch(index->LinkedOutputsFileNo, linkedOutputsBegin + firstLinked.Offset, linkedBytes);
  xmstream blockData;
  xmstream linkedOutputsData;
  if (!blockDb.blockReader().read(index->FileNo, index->FileOffset + 8 + firstTx.Offset, blockData.reserve(txBytes), txBytes) ||
      !blockDb.linkedOutputsReader().read(index->LinkedOutputsFileNo, linkedOutputsBegin + firstLinked.Offset,
                                          linkedOutputsData.reserve(linkedBytes), linkedBytes))
    return EStoredTxsResult::Corrupted;

  blockData.seekSet(0);
  linkedOutputsData.seekSet(0);
  txs.resize(rows.size());
  for (size_t i = 0; i < rows.size(); i++) {
    const CTxInfo &row = rows[i];
    CStoredTx &tx = txs[i];
    tx.TxId = row.TxId;
    tx.Size = row.Tx.Size;
    if (!BC::unserializeAndCheck(blockData, tx.Tx) ||
        blockData.offsetOf() != row.Tx.Offset + row.Tx.Size - firstTx.Offset ||
        !BTC::unserializeAndCheck(linkedOutputsData, tx.LinkedOutputs) ||
        linkedOutputsData.offsetOf() != row.LinkedOutputs.Offset + row.LinkedOutputs.Size - firstLinked.Offset ||
        (row.TxIndex && tx.LinkedOutputs.TxIn.size() != tx.Tx.TxIn.size()))
      return EStoredTxsResult::Corrupted;
  }
  return EStoredTxsResult::Done;
}

}
}
