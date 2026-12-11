// Copyright (c) 2026 Ivan K.
// Copyright (c) 2026 The BCNode developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#pragma once

#include "common/blockDataBase.h"

namespace BC {
namespace DB {
struct CUtxoSegmentRecords;
}
}

// The buffers a segment is laid out and linked in. The pipeline hands them from a connected
// segment to the next preparation: the sizes repeat, and fresh memory of that size is paid for in
// page faults
CLinkLayoutPtr makeLinkLayout();

// What a segment answers before the chain state matters, on the preparation thread: proof of
// work, the checks a block answers for itself, and the layout of its inputs and outputs by link
// shards. Nothing that needs the chain state is started here: a part of it done early is done
// again at the connect. A block that fails is marked invalid with the blocks of the segment above
// it, and the segment fails whole
bool prepareSegment(BC::Common::ChainParams &chainParams,
                    BC::DB::Storage &storage,
                    CParallelRunner &runner,
                    CSegment &segment);

// What only the state right before the segment answers, on the connect thread: the coin every
// input spends - an earlier output of the segment or one of the utxo database - the chainstate
// checks of every block and the scripts of every transaction. The best chain of blockIndex ends
// at the parent of the segment. utxoChanges: what the segment changes in the utxo database. A
// block that fails is marked invalid with the blocks of the segment above it, and the segment
// fails whole
bool linkSegment(BlockInMemoryIndex &blockIndex,
                 BC::Common::ChainParams &chainParams,
                 BC::DB::Storage &storage,
                 CParallelRunner &runner,
                 CSegment &segment,
                 EScriptCheck scriptCheck,
                 BC::DB::CUtxoSegmentRecords *&utxoChanges);
