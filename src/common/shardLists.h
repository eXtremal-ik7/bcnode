// Copyright (c) 2026 Ivan K.
// Copyright (c) 2026 The BCNode developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#pragma once

#include <cstddef>
#include <vector>

// Items sorted into shards by several writers at once, their order kept. The input is cut into
// parts that follow one another; a part has one writer and lists of its own, so the writers
// share nothing. A shard read part after part gives its items in the order of the input
template<typename T>
class CShardLists {
public:
  // Empties the lists and keeps their memory: a fill of about the same size allocates nothing
  void reset(size_t partsNum, size_t shardsNum) {
    PartsNum_ = partsNum;
    ShardsNum_ = shardsNum;
    if (Lists_.size() < partsNum * shardsNum)
      Lists_.resize(partsNum * shardsNum);
    for (std::vector<T> &list: Lists_)
      list.clear();
  }

  size_t partsNum() const { return PartsNum_; }
  size_t shardsNum() const { return ShardsNum_; }

  // By the writer of the part alone
  void push(size_t part, size_t shard, const T &item) { Lists_[part * ShardsNum_ + shard].push_back(item); }

  // Every item of the shard in the order of the input. An item stays in its place until the
  // next reset
  template<typename Fn>
  void forEach(size_t shard, Fn &&fn) const {
    for (size_t part = 0; part < PartsNum_; part++) {
      for (const T &item: Lists_[part * ShardsNum_ + shard])
        fn(item);
    }
  }

private:
  size_t PartsNum_ = 0;
  size_t ShardsNum_ = 0;
  // The lists of a part side by side, apart from those of the other writers
  std::vector<std::vector<T>> Lists_;
};
