// Copyright (c) 2020 Ivan K.
// Copyright (c) 2020 The BCNode developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#pragma once

#include "BC/bc.h"
#include "common/intrusive_ptr.h"
#include "common/inbox.h"
#include "common/parallelRunner.h"
#include "common/scriptCheck.h"
#include "dbengine/rawvector.h"

#include <atomic>
#include <deque>
#include <functional>
#include <memory>
#include <thread>
#include <vector>

class BlockInMemoryIndex;

namespace BC {
namespace DB {
class Storage;
struct CUtxoSegmentLayer;
}
}

// One continuous piece of a candidate chain. Deserialization happens before the pipeline; this
// object carries only indexes and decoded blocks through validation, input linking and connect.
struct CSegment {
  struct CObject {
    BC::Common::BlockIndex *Index = nullptr;
    intrusive_ptr<BC::Common::CIndexCacheObject> Object;
    // Passed its own checks: work, standalone and contextual
    bool Valid = true;
    // To be announced to peers once connected
    bool Relay = false;
    // Every coin it spends exists; false is a verdict of the linking or of the lookup at connect
    bool Completable = true;
    // Transactions whose scripts the preparation checked, one bit each; empty when it checked none
    std::vector<uint64_t> ScriptsChecked;
  };

  // An input spending a coin older than the segment. Only the state immediately before connect
  // can answer it. The outpoint rides along: the connect asks the database for it without going
  // back to the transaction, which is out of the processor's cache by then
  struct CInput {
    uint32_t Object; // position of its block in the segment
    uint32_t TxIdx;
    uint32_t InIdx;
    uint32_t Ordinal; // block-wide, where its coin word goes
    uint8_t Tx[32]; // the outpoint: transaction
    uint32_t Index; // and output
  };

  std::vector<CObject> Blocks;
  // In chain order: what the connect writes for them goes through a block's links in a row
  CScratchVector<CInput> Inputs;
  size_t Size = 0;
  // The block the segment was cut after: the path starts over there if its preparation fails
  BC::Common::BlockIndex *Base = nullptr;

  // Blocks already in the chain, replayed at startup for the databases behind it: decoded and
  // validated, the segment takes its turn on the connect thread but does not alter the active chain
  bool Replay = false;

  // Built by the preparation of a segment of several blocks, published whole by the connect
  std::shared_ptr<BC::DB::CUtxoSegmentLayer> UtxoLayer;

  // A replay segment outlives the sink: every database reads it on its own thread, the poster
  // too. The last share released frees the blocks, which is what lets the cache fall while the
  // reader is stopped on its size - it cannot free them by reading more
  void shareAdd(size_t count) { Shares_.fetch_add(count, std::memory_order_relaxed); }
  static void shareRelease(CSegment *segment) {
    if (segment->Shares_.fetch_sub(1, std::memory_order_acq_rel) == 1)
      delete segment;
  }

private:
  std::atomic<size_t> Shares_ = 0;
};

// The blocks to connect next, in chain order: from above the frontier up to the tip. A tip on a
// branch that leaves the chain below the frontier starts the path where it leaves
struct CChainPath {
  // The last block cut into a segment
  BC::Common::BlockIndex *Frontier = nullptr;
  // The best ready tip known, the end of the path
  BC::Common::BlockIndex *Tip = nullptr;
  std::deque<BC::Common::BlockIndex*> Blocks;
  // Serialized size of the blocks
  size_t Bytes = 0;

  // An empty path that stands at the block given
  void restart(BC::Common::BlockIndex *frontier);
  // A ready tip to consider: with more work than the current one it becomes the end of the path,
  // unless a block that leads to it is invalid. A tip on another branch replaces the path
  void newTip(BC::Common::BlockIndex *tip);
  // Whether the path leaves the chain below the frontier. The path must not be empty
  bool switchesBranch() const { return Blocks.front()->Prev != Frontier; }
  // Cuts the front of the path off as a segment: its first block, and the next ones while the
  // segment stays within both limits. The frontier moves to the last block cut
  std::unique_ptr<CSegment> cut(size_t blocksLimit, size_t sizeLimit);
};

// How blocks come to the pipeline. Live: one by one - what is on the path is cut at once. Sync: in
// a continuous run, to be accumulated - a path shorter than the minimum waits for more
enum class EBlockPipelineMode { Live, Sync };

// Connects blocks to the chain in segments. Ready blocks stand on the path; one thread prepares
// the next segment while another connects the previous one. Whoever posts an event may become
// the combiner: it alone changes the state and hands out the work
class CBlockPipeline {
public:
  struct CParams {
    size_t SegmentSizeLimit = 256*1048576;
    size_t SegmentBlocksLimit = 262144;
    // The least a segment takes in the sync mode: the tail waits until either is reached
    size_t SegmentMinSize = 32*1048576;
    size_t SegmentMinBlocks = 32768;
    // Decoded blocks the cache may hold before whoever reads them is told to hold on
    size_t PreparedSizeLimit = 4096*1048576ull;
    // 0 means hardware_concurrency().
    unsigned WaveThreads = 0;
    bool Prefetch = true;
    EScriptCheck ScriptCheck = EScriptCheck::New;
  };

  // Starts the prepare and connect threads; the chain goes on from the best block of the index
  void start(BlockInMemoryIndex &blockIndex,
             BC::Common::ChainParams &chainParams,
             BC::DB::Storage &storage,
             const CParams &params);
  // Contract: nobody adds blocks by now. Waits like waitAll(), then ends both threads
  void stop();
  ~CBlockPipeline() { stop(); }

  // Input

  // From addHeader/addBlock - a new block is ready to connect. The calling thread may become
  // the combiner and hand out work here, but never waits for the work
  void submit(BC::Common::BlockIndex *tip);
  // From reindex/network - Sync while blocks come in a continuous run, Live when the run is over
  void setMode(EBlockPipelineMode mode);
  // At startup, from dbConnectBlocks - stored blocks to replay into databases behind the chain.
  // One at a time: the sender calls waitAll() before the next one
  void submitReplaySegment(std::unique_ptr<CSegment> segment);

  // Output, called on the connect thread

  // The blocks of a connected segment that are to be relayed
  typedef std::function<void(const std::vector<BC::Common::BlockIndex*>&)> CRelayCallback;
  void setRelayCallback(CRelayCallback callback) { RelayCallback_ = std::move(callback); }
  // A replay segment in its turn, for the databases behind the chain
  typedef std::function<void(std::unique_ptr<CSegment>)> CReplaySink;
  void setReplaySink(CReplaySink sink) { ReplaySink_ = std::move(sink); }

  // Flow control for whoever reads blocks

  // Whether to hold on: a database or the cache of decoded blocks is over its limit
  bool throttled() const;
  // Returns when nothing waits to be handled and nothing is in work: all that was submitted is
  // connected, except a tail the sync mode holds for more
  void waitAll();

private:
  // A job is also its completion event: ownership travels from the combiner to a worker and
  // back, without allocating a second node. Other events are consumed by the combiner once
  struct CEvent {
    enum class EType {
      // From addHeader/addBlock - a new block is ready to connect
      NewIncomingBlock,
      // From the prepare thread - segment preparation has finished
      SegmentPrepared,
      // From the connect thread - segment connect has finished
      SegmentConnected,
      // At startup, from dbConnectBlocks - stored blocks to replay into databases behind the chain
      ReplaySegmentSubmitted,
      // From reindex/network - switch to the sync mode or back to the live mode
      ModeSwitchRequested
    };

    explicit CEvent(EType type) : Type(type) {}
    EType Type;
    // The link of the inbox
    CEvent *Next = nullptr;
    // NewIncomingBlock: the block
    BC::Common::BlockIndex *Tip = nullptr;
    // A job, its completion, a replay: the segment
    std::unique_ptr<CSegment> Segment;
    // SegmentPrepared, SegmentConnected: whether the job succeeded
    bool Ok = true;
    // ModeSwitchRequested: the mode asked for
    EBlockPipelineMode Mode = EBlockPipelineMode::Live;
  };

  // One outstanding job per worker. Only the combiner gives work, only this worker takes it.
  // The thread sleeps on its state word, so there is no separate sleep/wakeup race.
  struct CWorker {
    enum class EState : uint32_t { Empty, Job, End };
    std::atomic<EState> State = EState::Empty;
    // Published by State
    CEvent *Job = nullptr;
    std::thread Thread;
    // Combiner only: a job is given and its completion is not handled yet. The thread is done
    // earlier, but the state of the pipeline knows the result only when the event is handled
    bool Busy = false;
    // Combiner only: the worker is busy from here on
    void give(CEvent *event);
    // The job given, or nullptr when the thread is to end
    CEvent *take();
    // Ends the thread; it must be free
    void stop();
  };

  // Events: any thread posts one, a single thread at a time handles them and then hands out work
  void post(CEvent *event);
  void combiner();
  void handle(std::unique_ptr<CEvent> event);

  // What the combiner may start now, and starting it
  bool idle() const;
  bool canStartConnect() const;
  void startConnect();
  bool enoughBlocksForSegment() const;
  bool canStartPreparation() const;
  void startPreparation();

  // An invalid block: the path starts over at the block given
  void restartPath(BC::Common::BlockIndex *from);

  void prepareWorker();
  void connectWorker();

private:
  BlockInMemoryIndex *BlockIndex_ = nullptr;
  BC::Common::ChainParams *ChainParams_ = nullptr;
  BC::DB::Storage *Storage_ = nullptr;
  CParams Params_;
  CRelayCallback RelayCallback_;
  CReplaySink ReplaySink_;

  CParallelRunner Runner_;
  // One segment is prepared while another connects: the waves of two prepared together
  // only shared the same processors
  CWorker PrepareWorker_;
  CWorker ConnectWorker_;
  // Events posted and not handled yet, plus one while anything is in work. Zero is what
  // waitAll() sleeps for
  std::atomic<uint32_t> Unfinished_ = 0;

  CInbox<CEvent> Combiner_;
  // Everything below belongs to the combiner

  // The segment prepared, until the connect thread is free to take it; no other is prepared
  // meanwhile. A replay segment comes prepared
  std::unique_ptr<CEvent> Prepared_;
  CChainPath Path_;
  EBlockPipelineMode Mode_ = EBlockPipelineMode::Live;
};
