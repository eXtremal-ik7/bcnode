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
  result.Block = index->Header.GetHash();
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

  // Announced before the first read, so the disk can serve both at once. The 4 bytes are the length
  // in front of the linked outputs of a block
  const uint32_t linkedOutputsOffset = index->LinkedOutputsFileOffset + txInfo.LinkedOutputs.Offset + 4;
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

  stream.reset();
  if (!blockDb.linkedOutputsReader().read(index->LinkedOutputsFileNo,
                                          linkedOutputsOffset,
                                          stream.reserve(txInfo.LinkedOutputs.Size),
                                          txInfo.LinkedOutputs.Size)) {
    result.DataCorrupted = true;
    return false;
  }

  stream.seekSet(0);
  // The engine's own form, always in Bitcoin's encoding; see the writer in blockDataBase
  if (!BTC::unserializeAndCheck(stream, result.LinkedOutputs) || stream.remaining() ||
      !inputsLinked(txInfo, result)) {
    result.DataCorrupted = true;
    return false;
  }

  return true;
}

}
}
