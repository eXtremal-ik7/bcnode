// Copyright (c) 2026 Ivan K.
// Copyright (c) 2026 The BCNode developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include "BC/bc.h"
#include <gtest/gtest.h>

#include <algorithm>
#include <string>
#include <vector>

using CTransaction = BC::Proto::CTransaction;

// Transactions of different sizes, every third one with a witness
static void makeTransactions(size_t count, xvector<CTransaction> &transactions)
{
  transactions.resize(count);
  for (size_t i = 0; i < count; i++) {
    CTransaction &tx = transactions[i];
    tx.Version = 2;
    tx.LockTime = static_cast<uint32_t>(i);
    tx.TxIn.resize(1 + i % 4);
    for (auto &txIn: tx.TxIn) {
      txIn.PreviousOutputHash.setNull();
      txIn.PreviousOutputIndex = static_cast<uint32_t>(i);
      txIn.Sequence = 0xFFFFFFFF;
      txIn.ScriptSig.resize(i * 37 % 300);
      std::fill(txIn.ScriptSig.begin(), txIn.ScriptSig.end(), static_cast<uint8_t>(i));
      if (i % 3 == 0) {
        txIn.WitnessStack.resize(2);
        txIn.WitnessStack[1].resize(64);
        std::fill(txIn.WitnessStack[1].begin(), txIn.WitnessStack[1].end(), static_cast<uint8_t>(i));
      }
    }
    tx.TxOut.resize(1 + i % 5);
    for (auto &txOut: tx.TxOut) {
      txOut.Value = static_cast<int64_t>(i) * 1000;
      txOut.PkScript.resize(25);
      std::fill(txOut.PkScript.begin(), txOut.PkScript.end(), static_cast<uint8_t>(i));
    }
  }
}

static std::string bytesOf(const CTransaction &tx)
{
  xmstream stream;
  BTC::serialize(stream, tx);
  return std::string(stream.data<char>(), stream.sizeOf());
}

TEST(elementReader, skip_and_read)
{
  const size_t count = 300;
  xvector<CTransaction> transactions;
  makeTransactions(count, transactions);
  xmstream stored;
  BTC::serialize(stored, transactions);

  for (size_t target: {size_t(0), size_t(1), size_t(7), size_t(150), count - 1}) {
    xmstream stream(stored.data(), stored.sizeOf());
    BTC::CElementReader<CTransaction> reader(stream);
    ASSERT_EQ(reader.count(), count);
    ASSERT_TRUE(reader.skip(target));
    for (size_t i = target; i < std::min(target + 3, count); i++) {
      CTransaction tx;
      ASSERT_TRUE(reader.read(tx));
      EXPECT_EQ(bytesOf(tx), bytesOf(transactions[i]));
    }
  }

  xmstream stream(stored.data(), stored.sizeOf());
  BTC::CElementReader<CTransaction> reader(stream);
  EXPECT_TRUE(reader.skip(count));
  EXPECT_EQ(stream.remaining(), 0u);
  CTransaction tx;
  EXPECT_FALSE(reader.read(tx));
  EXPECT_FALSE(reader.skip(1));
}

// Cut anywhere, the data gives the elements that are whole and nothing past them
TEST(elementReader, truncated)
{
  xvector<CTransaction> transactions;
  makeTransactions(5, transactions);
  xmstream stored;
  BTC::serialize(stored, transactions);

  size_t whole = 1;
  std::vector<size_t> ends;
  for (const CTransaction &tx: transactions)
    ends.push_back(whole += bytesOf(tx).size());

  for (size_t size = 0; size < stored.sizeOf(); size++) {
    const size_t expected = std::upper_bound(ends.begin(), ends.end(), size) - ends.begin();
    for (bool skipping: {false, true}) {
      std::vector<uint8_t> cut(stored.data<uint8_t>(), stored.data<uint8_t>() + size);
      xmstream stream(cut.data(), cut.size());
      BTC::CElementReader<CTransaction> reader(stream);
      size_t got = 0;
      CTransaction tx;
      while (skipping ? reader.skip(1) : reader.read(tx))
        got++;
      EXPECT_EQ(got, expected) << "size " << size;
    }
  }
}

// The beginning of a vector with more elements than there are bytes
TEST(elementReader, beginning_of_long_vector)
{
  xvector<CTransaction> transactions;
  makeTransactions(1, transactions);
  xmstream stream;
  BTC::serializeVarSize(stream, 100000);
  BTC::serialize(stream, transactions[0]);
  stream.seekSet(0);

  BTC::CElementReader<CTransaction> reader(stream);
  EXPECT_EQ(reader.count(), 100000u);
  CTransaction tx;
  ASSERT_TRUE(reader.read(tx));
  EXPECT_EQ(bytesOf(tx), bytesOf(transactions[0]));
  EXPECT_FALSE(reader.read(tx));
}
