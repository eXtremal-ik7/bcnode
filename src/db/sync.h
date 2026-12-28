#pragma once

#include "common/blockDataBase.h"

namespace BC {
namespace DB {

class BaseInterface;
class Archive;

bool dbDisconnectBlocks(BC::DB::BaseInterface &db,
                        BlockInMemoryIndex &blockIndex,
                        BC::Common::ChainParams &chainParams,
                        BC::DB::Storage &storage,
                        std::vector<BC::Common::BlockIndex *> &forDisconnect);

// Feeds the databases the blocks they missed. The chain is settled and holds all of them, so
// nothing is selected, validated or written back: the walk starts at the lowest block anyone
// still needs, the reader decodes each wave and the pipeline returns batches in order. Databases
// wake up at different heights and each takes its own tail of a batch
// (Archive::setConnectFrom); archiveFirstBlocks holds the first block of txinfo too when the
// archive needs it; archive may be null - the utxo-only path has none
bool dbConnectBlocks(BC::DB::UTXODb &utxoDb,
                     BC::Common::BlockIndex *utxoFirstBlock,
                     const std::vector<BC::Common::BlockIndex*> &archiveFirstBlocks,
                     BC::DB::Archive *archive,
                     BlockInMemoryIndex &blockIndex,
                     BC::Common::ChainParams &chainParams,
                     BC::DB::Storage &storage,
                     CBlockPipeline &pipeline,
                     const CBlockPipeline::CParams &params,
                     const char *name);

// How every way of bringing the databases up to date ends, the replay above and the reindex
// alike: what the databases put off is built and, if the config asks for it, the compaction is
// waited for - before the caller prints its speed
bool dbFinishSync(BC::DB::Storage &storage, bool buildIndexes);

}
}
