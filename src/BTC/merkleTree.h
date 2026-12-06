// Copyright (c) 2020 Ivan K.
// Copyright (c) 2020 The BCNode developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#pragma once

#include "libpow/baseBlob.h"
#include <memory>

namespace BTC {

BaseBlob<256> calculateMerkleRoot(BaseBlob<256> *hashes, size_t size);
BaseBlob<256> calculateMerkleRoot(BaseBlob<256> hash, BaseBlob<256> *tree, size_t treeSize, size_t index);

template<typename BlockTy>
BaseBlob<256> calculateBlockMerkleRoot(const BlockTy &block)
{
  size_t txNum = block.Vtx.size();
  std::unique_ptr<BaseBlob<256>[]> hashes(new BaseBlob<256>[txNum]);

  // Get hashes for all transactions
  for (size_t i = 0; i < txNum; i++)
    hashes[i] = block.Vtx[i].getTxId();

  return calculateMerkleRoot(hashes.get(), txNum);
}

// A transaction without a witness has its txid for the wtxid, so that one comes from txIds
template<typename BlockTy, typename TxIdsTy>
BaseBlob<256> calculateBlockWitnessMerkleRoot(const BlockTy &block, const TxIdsTy &txIds)
{
  size_t txNum = block.Vtx.size();
  std::unique_ptr<BaseBlob<256>[]> hashes(new BaseBlob<256>[txNum]);

  // Get hashes for all transactions
  if (txNum >= 1)
    hashes[0].setNull();
  for (size_t i = 1; i < txNum; i++)
    hashes[i] = block.Vtx[i].hasWitness() ? block.Vtx[i].getWTxid() : txIds[i];

  return calculateMerkleRoot(hashes.get(), txNum);
}

}
