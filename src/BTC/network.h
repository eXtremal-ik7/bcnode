#pragma once

#include "config4cpp/Configuration.h"
#include "common/blockDataBase.h"
#include "common/blockSource.h"
#include "common/hostAddress.h"
#include "common/mempool.h"
#include "common/serializedDataCache.h"
#include "txRelay.h"
#include "common/thread.h"
#include "../loguru.hpp"

#include <asyncio/asyncio.h>
#include <asyncio/socket.h>
#include <asyncioextras/btc.h>

#include <p2putils/xmstream.h>
#include <openssl/rand.h>
#include <tbb/concurrent_queue.h>
#include <tbb/concurrent_unordered_map.h>
#include <array>
#include <chrono>
#include <functional>
#include <set>
#include <string_view>


struct BCNodeContext;

namespace BC {
namespace Network {

class Node;
class Peer;

class PeerEmptyDeleter {
public:
  void operator()(Peer*) {}
};

typedef atomic_intrusive_ptr<Peer, PeerEmptyDeleter> AtomicPeerPtr;
typedef intrusive_ptr<Peer, PeerEmptyDeleter> PeerPtr;

static constexpr std::chrono::time_point<std::chrono::steady_clock> TimeUnknown = std::chrono::time_point<std::chrono::steady_clock>::max();

class alignas(512) Peer {
private:
  Peer(BlockInMemoryIndex &blockIndex,
       BC::Common::ChainParams &chainParams,
       BC::DB::Storage &storage,
       Node *node,
       asyncBase *base,
       unsigned threadsNum,
       unsigned rtThreadsNum,
       HostAddress address,
       aioObject *object,
       const char *name);

public:
  Peer(const Peer&) = delete;
  Peer(Peer&&) = delete;
  ~Peer();

  void start();

  // For the transaction relay, which keeps peers past their disconnect notice
  bool deleted() const { return Deleted_.load(std::memory_order_relaxed) != 0; }
  void requestTransactions(const xvector<BC::Proto::TxHashTy> &txids);
  // Handshake done, and its version message asked for transaction announcements
  bool wantsTransactions() const { return IsConnected.load(std::memory_order_acquire) && Relay_; }
  void announceTransactions(const xvector<BC::Proto::TxHashTy> &txids);
  // The peer's feefilter (BIP133), per 1000 virtual bytes: nothing cheaper is announced to it
  std::atomic<int64_t> FeeFilter = 0;
  // Memory held by this peer's messages waiting for the mempool writer
  std::atomic<size_t> RelayQueuedBytes = 0;
  // Set by the mempool writer: a transaction of the peer fails the scripts a block is checked
  // under. The peer's thread disconnects it at its next transaction
  std::atomic<bool> RelayPunished = false;

public:
  uintptr_t ref_fetch_add(uintptr_t tag) { return objectIncrementReference(btcSocketHandle(Socket), tag); }
  uintptr_t ref_fetch_sub(uintptr_t tag) { return objectDecrementReference(btcSocketHandle(Socket), tag); }

private:
  enum class MessageTy : unsigned {
    unknown = 0,
    addr,
    block,
    feefilter,
    getaddr,
    getblocks,
    getdata,
    getheaders,
    headers,
    inv,
    notfound,
    ping,
    pong,
    reject,
    tx,
    verack,
    version,
    last
  };

  struct InternalMessage {
    PeerPtr Source;
    MessageTy Type;
    void *Data;
    size_t Size;
    size_t MemorySize;
    std::chrono::time_point<std::chrono::steady_clock> Time;
    // headers only: keeps the message accounted in its block source until handled
    HeadersMessageToken HeadersToken;
    InternalMessage() : Data(nullptr) {}
    InternalMessage(Peer *peer, MessageTy type, void *data, size_t size, size_t memorySize) :
      Source(peer), Type(type), Data(data), Size(size), MemorySize(memorySize), Time(std::chrono::steady_clock::now()) {}
    ~InternalMessage() {
      operator delete(Data);
    }
  };

  static constexpr const char *messageName(MessageTy type);
  // Read from every worker at once: lookups only, an unknown command is never inserted
  static const std::unordered_map<std::string_view, MessageTy> MessageTypeMap_;
  static std::atomic<unsigned> ActiveThreads_;
  static tbb::concurrent_queue<InternalMessage*> MessageQueue_;


  bool startHeavyOperation(bool *heavyOperation, bool *heavyOperationStarted) {
    *heavyOperation = true;
    *heavyOperationStarted = ActiveThreads_++ < WorkerThreadsNum_;
    return *heavyOperationStarted;
  }

  void finishHeavyOperation(bool heavyOperation) {
    if (!heavyOperation)
      return;
    ActiveThreads_--;
    // After the slot is given back: a message queued by a thread that found every slot taken is
    // seen either by this check or by that thread's own
    while (!MessageQueue_.empty()) {
      if (ActiveThreads_++ >= WorkerThreadsNum_) {
        ActiveThreads_--;
        break;
      }
      processMessageQueue();
      ActiveThreads_--;
    }
  }

  static void socketDestructorCb(aioObjectRoot*, void *arg);
  static void eventDestructorCb(aioUserEvent*, void *arg);
  static void blockDownloadCb(aioUserEvent*, void *arg);
  static void pingEventCb(aioUserEvent*, void *arg);
  static void uploadSentCb(AsyncOpStatus, BTCSocket*, void *arg);

  static void onConnectCb(AsyncOpStatus status, aioObject*, void *arg) { static_cast<Peer*>(arg)->onConnect(status); }
  static void onMessageCb(AsyncOpStatus status, BTCSocket*, char*, xmstream*, void *arg) { static_cast<Peer*>(arg)->onMessage(status); }

  void onConnect(AsyncOpStatus status);
  void onMessage(AsyncOpStatus status);
  static void processMessageQueue();

  // False drops the peer
  bool onVersion(BC::Proto::CMessageVersion &version);
  void onVerAck();
  void onGetAddr();
  void onHeaders(BC::Proto::CMessageHeaders &getheaders, HeadersMessageToken &&token);
  void onGetBlocks(BC::Proto::CMessageGetBlocks &getblocks);
  void onGetData(BC::Proto::CMessageGetData &getdata);
  void uploadInventory(const BC::Proto::CInventoryVector *begin, const BC::Proto::CInventoryVector *end);
  void resumeUpload();
  void onGetHeaders(BC::Proto::CMessageGetHeaders &getheaders);
  void onPing(BC::Proto::CMessagePing &ping);
  void onPong(BC::Proto::CMessagePong &pong);
  void onInv(BC::Proto::CMessageInv &inv);
  void onNotFound(BC::Proto::CMessageInv &notfound);
  // Takes ownership of the unpack2 allocation
  bool onTx(BC::Proto::CTransaction *tx, size_t size);
  // Takes ownership of the serialized block data
  void onBlockData(void *data, size_t size, size_t memorySize, std::chrono::time_point<std::chrono::steady_clock> receivedTime);
  void onReject(BC::Proto::CMessageReject &reject);

  // Synchronization
  void downloadHeaders(xvector<BC::Proto::BlockHashTy> &&blockLocator, const BC::Proto::BlockHashTy &hashStop);
  bool startDownloadBlocks();
  void downloadBlocks(std::vector<BC::Proto::BlockHashTy> &hashes);
  void cancelDownloadBlocks();
  void ping();

  bool fetchQueuedBlocks(xvector<BC::Proto::BlockHashTy> &hashes);
  void scheduleBlocksDownload(uint64_t usTimeout);
  void getData(const BC::Proto::CMessageGetData &getdata);
  void inv(const xvector<BC::Proto::BlockHashTy> &hashes);

  // Timer events are started from worker threads while RemovePeer can run on another one; a start
  // racing deleteUserEvent touches a freed event. Every start runs inside enter/leave and the
  // delete request is executed by whoever leaves last (low bits: 1 = requested, 2 = done; users step 4)
  bool enterEventScope() {
    if (!(EventUsers_.fetch_add(4) & 1))
      return true;
    leaveEventScope();
    return false;
  }

  void leaveEventScope() {
    unsigned state = EventUsers_.fetch_sub(4) - 4;
    // Entries after the request are possible, so "requested, no users" converts to "done" exactly once
    while (state == 1) {
      if (EventUsers_.compare_exchange_weak(state, 3)) {
        deleteUserEvent(blockDownloadEvent);
        deleteUserEvent(pingEvent);
        return;
      }
    }
  }

  void deleteEvents() {
    EventUsers_.fetch_add(4);
    EventUsers_.fetch_or(1);
    leaveEventScope();
  }

private:
  static constexpr unsigned AvgWindowSize = 8;
  static constexpr uint64_t ConnectTimeout = 60*1000000;
  static constexpr int64_t HandshakeTimeoutInSeconds = 120;
  static constexpr int64_t PingResponseTimeoutInSeconds = 30;
  static constexpr int64_t HeadersResponseTimeoutInSeconds = 12;
  static constexpr int64_t BlockDownloadingTimeoutInSeconds = 60;
  static constexpr size_t Limit = 67108864; // 64Mb
  // Entries in one message, as Core has them: a message of the size limit holds millions
  static constexpr size_t MaxInventorySize = 50000;
  static constexpr size_t MaxHeadersSize = BC::Configuration::MaxHeadersResults;
  static constexpr size_t MaxLocatorSize = 101;
  static constexpr size_t MaxUserAgentSize = 256;
  // The first protocol version with feefilter (BIP133)
  static constexpr uint32_t FeeFilterVersion = 70013;
  // Blocks sent on the peer's request and not yet taken by its socket
  static constexpr size_t MaxUploadQueuedBytes = Limit;

  template<typename T, size_t size> T avg(const std::array<T, size> &data, unsigned currentIdx, T defaultValue) const {
    T sum = 0;

    if (currentIdx >= data.size()) {
      for (auto &v: data)
        sum += v;
      return sum / static_cast<T>(data.size());
    } else {
      for (unsigned i = 0; i < currentIdx; i++)
        sum += data[i];
      return currentIdx ? sum / currentIdx : defaultValue;
    }
  }

private:
  BlockInMemoryIndex &BlockIndex_;
  BC::Common::ChainParams &ChainParams_;
  BC::DB::Storage &Storage_;
  HostAddress Address;
  std::string Name;

  Node *ParentNode = nullptr;
  asyncBase *Base = nullptr;
  BTCSocket *Socket = nullptr;
  unsigned ThreadsNum_ = 0;
  unsigned WorkerThreadsNum_ = 0;
  std::atomic<unsigned> Deleted_ = 0;
  std::atomic<unsigned> EventUsers_ = 0;

  xmstream ReceiveStream;
  char Command[12];

  bool Incoming = false;
  std::atomic<bool> VersionReceived = false;
  std::atomic<bool> VerackReceived = false;
  std::atomic<bool> IsConnected = false;
  const std::chrono::time_point<std::chrono::steady_clock> CreatedTime_ = std::chrono::steady_clock::now();

  // Peer height: the version message gives the value at handshake, noteHeight keeps it current
  std::atomic<uint32_t> StartHeight = 0;
  uint32_t ProtocolVersion = 0;
  uint64_t Services = 0;
  // The peer wants transaction announcements (version.Relay)
  bool Relay_ = true;
  std::string UserAgent_;
  // Another bcnode: it serves headers from memory and its handlers of one peer run side by side, so
  // the limits kept for Core peers are not its
  bool IsBCNode_ = false;

  // Downloading area
  bool IsProducerPeer_ = false;
  // Last header of the download this peer is the producer of, null before the first
  BC::Common::BlockIndex *HeadersTip_ = nullptr;
  atomic_intrusive_ptr<BlockSource> BlockSource_;
  BC::Proto::BlockHashTy headerChainHeight;
  BC::Common::BlockIndex *LastKnownBlock_ = nullptr;
  BC::Common::BlockIndex *LastAskedBlock_ = nullptr;

  aioUserEvent *blockDownloadEvent = nullptr;
  aioUserEvent *pingEvent = nullptr;
  std::atomic<uint32_t> blockDownloading = 0;
  std::atomic<uint32_t> receivedBlocks = 0;
  std::set<BC::Proto::BlockHashTy> ScheduledToDownload_;
  size_t LastBatchSize_ = 1;

  // What asyncio keeps for a peer that reads slower than it asks: the send queue has no bound
  struct CUploadMessage {
    Peer *Source;
    size_t Size;
  };
  std::atomic<size_t> UploadQueuedBytes_ = 0;
  // The rest of a getdata met with a full send queue: uploaded when the queue drains. A stack, as
  // two getdata of one peer may be in work at once
  struct CPausedGetData {
    std::vector<BC::Proto::CInventoryVector> Inventory;
    CPausedGetData *Next;
  };
  std::atomic<CPausedGetData*> PausedGetData_ = nullptr;
  // Entries put aside, the stack is bounded by them
  std::atomic<size_t> PausedInventory_ = 0;

  // Statistics area
  unsigned DownloadTimesIdx_ = 0;
  std::array<unsigned, AvgWindowSize> DownloadTimes_;
  std::chrono::time_point<std::chrono::steady_clock> BlockDownloadingStartTime_ = TimeUnknown;

  unsigned PingTimesIdx_ = 0;
  unsigned PingIteration_ = 0;
  std::array<unsigned, AvgWindowSize> PingTimes_;
  std::chrono::time_point<std::chrono::steady_clock> PingStartTime_ = TimeUnknown;
  uint64_t PingLastNonce_ = 0;

  std::chrono::time_point<std::chrono::steady_clock> HeaderDownloadingStartTime_ = TimeUnknown;

  std::unique_ptr<uint64_t[]> ReceivedBytes_;
  // Sent-side slots are shared: the pipeline relay callback sends from the connect thread, which aliases worker0
  std::unique_ptr<std::atomic<uint64_t>[]> SentBytes_;
  std::unique_ptr<uint64_t[]> ReceivedCommands_;
  std::unique_ptr<std::atomic<uint64_t>[]> SentCommands_;

  bool isAlive();
  void finishHandshake();

  // Sync candidates are chosen by peer height, so a peer that moved on while connected must not
  // look like it stayed at its handshake height
  void noteHeight(uint32_t height) {
    if (height == std::numeric_limits<uint32_t>::max())
      return;
    uint32_t known = StartHeight.load(std::memory_order_relaxed);
    while (height > known && !StartHeight.compare_exchange_weak(known, height))
      continue;
  }

  unsigned averageDownloadTime() const { return avg(DownloadTimes_, DownloadTimesIdx_, 500u); }
  unsigned averagePing() const { return avg(PingTimes_, PingTimesIdx_, 100u); }

  uint64_t receivedBytes() const {
    uint64_t sum = 0;
    for (unsigned i = 0; i < ThreadsNum_; i++)
      sum += ReceivedBytes_[i];
    return sum;
  }

  uint64_t sentBytes() const {
    uint64_t sum = 0;
    for (unsigned i = 0; i < ThreadsNum_; i++)
      sum += SentBytes_[i].load(std::memory_order_relaxed);
    return sum;
  }

  uint64_t receivedMessages(MessageTy type) const {
    uint64_t sum = 0;
    unsigned numberOfMessages = static_cast<unsigned>(MessageTy::last);
    unsigned commandId = static_cast<unsigned>(type);
    for (unsigned i = 0; i < ThreadsNum_; i++)
      sum += ReceivedCommands_[i*numberOfMessages + commandId];
    return sum;
  }

  uint64_t sentMessages(MessageTy type) const {
    uint64_t sum = 0;
    unsigned numberOfMessages = static_cast<unsigned>(MessageTy::last);
    unsigned commandId = static_cast<unsigned>(type);
    for (unsigned i = 0; i < ThreadsNum_; i++)
      sum += SentCommands_[i*numberOfMessages + commandId].load(std::memory_order_relaxed);
    return sum;
  }

private:
  template<typename Fn> inline bool callHandlerEmpty(Fn proc) {
    aioBtcRecv(Socket, Command, ReceiveStream, Limit, afNone, 0, onMessageCb, this);
    std::invoke(proc, *this);
    return true;
  }

  template<typename Msg, typename Fn> inline bool callHandler(const char *cmd, Fn proc) {
      Msg data;
      if (unserializeAndCheck(ReceiveStream, data)) {
        aioBtcRecv(Socket, Command, ReceiveStream, Limit, afNone, 0, onMessageCb, this);
        std::invoke(proc, *this, data);
        return true;
      } else {
        LOG_F(INFO, "Peer %s: can't unserialize message %s", Name.c_str(), cmd);
        return false;
      }
  }

  // For a message that carries a list: the list is measured against the data before it gets its
  // memory, a count alone asks for none
  template<typename Msg, typename Fn> inline bool callHandlerUnpacked(const char *cmd, Fn proc) {
    size_t size = 0;
    Msg *msg = BC::unpack2<Msg>(ReceiveStream, &size);
    if (msg) {
      aioBtcRecv(Socket, Command, ReceiveStream, Limit, afNone, 0, onMessageCb, this);
      std::invoke(proc, *this, *msg);
      operator delete(msg);
      return true;
    } else {
      LOG_F(INFO, "Peer %s: can't unserialize message %s", Name.c_str(), cmd);
      return false;
    }
  }

  // The message and its vectors in one allocation, as for headers: InternalMessage frees it with
  // operator delete, and no destructor has to run
  template<typename Msg> inline bool pushInternalMessage(const char *cmd, MessageTy type) {
    size_t size = 0;
    Msg *msg = BC::unpack2<Msg>(ReceiveStream, &size);
    if (msg) {
      aioBtcRecv(Socket, Command, ReceiveStream, Limit, afNone, 0, onMessageCb, this);
      MessageQueue_.push(new InternalMessage(this, type, msg, size, 0));
      return true;
    } else {
      LOG_F(INFO, "Peer %s: can't unserialize message %s", Name.c_str(), cmd);
      return false;
    }
  }

  void sendMessage(MessageTy type, void *data, size_t size, btcSendCb *callback = nullptr, void *arg = nullptr);

private:
  friend class Node;

public:
  void serializeJson(xmstream &stream) const;
};

class Node {
private:
  typedef std::vector<BC::Proto::BlockHashTy> HashArray;

private:
  BlockInMemoryIndex *BlockIndex_;
  BC::Common::ChainParams *ChainParams_;
  BC::DB::Storage *Storage_;
  CBlockPipeline *Pipeline_;
  // How many blocks a headers producer may be below the highest peer: heights from handshakes taken
  // at one tip differ by a few blocks
  static constexpr uint32_t ProducerMaxBlocksBehind = 16;

  // Lives as long as the process; bcnode.cpp never destroys it
  config4cpp::Configuration *Config_ = nullptr;
  asyncBase *Base;
  unsigned ThreadsNum_;
  unsigned WorkerThreadsNum_;
  unsigned OutgoingConnectionsLimit_;
  unsigned IncomingConnectionsLimit_;
  bool MempoolEnabled_ = false;
  // Set by Sync() once in a run
  bool SyncFinished_ = false;
  tbb::concurrent_unordered_map<HostAddress, AtomicPeerPtr*, HostAddressCompare, HostAddressEqual> Peers;

  aioObject *bcNodeSocket = nullptr;
  aioObject *httpApiSocket = nullptr;
  aioObject *nativeApiSocket = nullptr;

  std::atomic<unsigned> OutgoingConnections_ = 0;
  std::atomic<unsigned> IncomingConnections_ = 0;
  // The accept that failed is asked for again by Sync
  std::atomic<bool> AcceptPaused_ = false;

  // Addresses to keep an outgoing connection to (DNS seeds, addnode, forceNode)
  struct SeedAddress {
    HostAddress Address;
    std::string Name;
    // The clock's epoch for an address not tried yet: no pause before the first attempt
    std::chrono::time_point<std::chrono::steady_clock> LastAttempt;
    // In a row, without a connection that lasted
    unsigned Attempts = 0;
  };

  // Synchonization data
  uint64_t LocalHostNonce_;
  BlockSourceList BlockSources_;
  // Highest block ever received from the network (monotone, orphans excluded). Anchors the
  // stalled-block collector across block source restarts: holes below it must stay requestable
  std::atomic<BC::Common::BlockIndex*> ReceivedFrontier_ = nullptr;
  std::vector<SeedAddress> Seeds_;
  aioUserEvent *SyncEvent = nullptr;

  // Reads the block index and the utxo database: the node goes before the storage on shutdown,
  // and the writer stops with it
  BC::Mempool::CMempool Mempool_;
  // Runs on the writer thread: ~Node stops the writer before it goes
  CTxRelay TxRelay_{Mempool_, *this};

  static void SyncCb(aioUserEvent*, void *arg) { static_cast<Node*>(arg)->Sync(); }
  static void bcnodeAcceptCb(AsyncOpStatus status, aioObject *object, HostAddress address, socketTy socketFd, void *arg) {
    Network::Node *node = static_cast<Network::Node*>(arg);
    if (status != aosSuccess) {
      // Out of descriptors, as a rule: the connection stays in the backlog, and an accept asked
      // for again at once fails again at once. The next Sync pass asks
      LOG_F(ERROR, "BCNode accept connection failed");
      node->AcceptPaused_.store(true, std::memory_order_release);
      return;
    }

    if (aioObject *accepted = newSocketIo(aioGetBase(object), socketFd))
      node->OnBCNodeConnection(address, accepted);
    else
      socketClose(socketFd);
    aioAccept(object, 0, bcnodeAcceptCb, arg);
  }

  void OnBCNodeConnection(HostAddress address, aioObject *object);

public:
  ~Node() { Mempool_.stop(); }

  // cfg is the parsed bcnode.conf, the same one the databases get: a coin whose network layer
  // has settings of its own reads them here, and the engine stays out of naming them
  void Init(BlockInMemoryIndex &blockIndex,
            BC::Common::ChainParams &chainParams,
            BC::DB::Storage &storage,
            CBlockPipeline &pipeline,
            asyncBase *base,
            unsigned threadsNum,
            unsigned workerThreadsNum,
            unsigned outgoingConnectionsLimit,
            unsigned incomingConnectionsLimit,
            config4cpp::Configuration *cfg) {
    Config_ = cfg;
    BlockIndex_ = &blockIndex;
    ChainParams_ = &chainParams;
    Storage_ = &storage;
    Pipeline_ = &pipeline;
    Base = base;
    ThreadsNum_ = threadsNum;
    WorkerThreadsNum_ = workerThreadsNum;
    OutgoingConnectionsLimit_ = outgoingConnectionsLimit;
    IncomingConnectionsLimit_ = incomingConnectionsLimit;
    MempoolEnabled_ = cfg->lookupBoolean("mempool", "enabled", false);
    SyncEvent = newUserEvent(base, 0, SyncCb, this);
    RAND_bytes(reinterpret_cast<unsigned char*>(&LocalHostNonce_), sizeof(LocalHostNonce_));
  }

  // Peers with a finished handshake; the map keeps a slot for every address ever seen
  size_t PeerCount() {
    size_t count = 0;
    enumeratePeers([&count](Peer *peer) { count += peer->IsConnected.load(std::memory_order_acquire); });
    return count;
  }
  size_t SeedCount() { return Seeds_.size(); }
  // Registered before Start(); connecting them is Sync's business, at start and after every drop
  void AddSeedAddress(const HostAddress &address, const char *name) { Seeds_.push_back({address, name, {}, 0}); }
  void AddPeer(const HostAddress &address, const char *name, aioObject *object);
  void RemovePeer(Peer *peer);
  void OnPeerConnected(Peer *peer);
  void OnGetAddr(Peer *peer);

  void Start();
  bool StartBCNodeServer(HostAddress address) { return StartTcpServer(address, "BCNode", &bcNodeSocket, bcnodeAcceptCb); }

  uint64_t localHostNonce() { return LocalHostNonce_; }
  bool mempoolEnabled() const { return MempoolEnabled_; }
  BC::Mempool::CMempool &mempool() { return Mempool_; }
  CTxRelay &txRelay() { return TxRelay_; }

  // Synchronization functions
  void Sync();
  void Sync(Peer *peer);
  void Sync(Peer *peer, const xvector<BC::Proto::CBlockHeaderNet> &headers, unsigned downloadTimeInMilliSeconds, HeadersMessageToken &&token);
  // Takes ownership of the serialized block data; header and hash are parsed from it
  void Sync(Peer *peer,
            const BC::Proto::BlockHashTy &hash,
            void *data,
            size_t size,
            size_t memorySize,
            bool scheduledBlock,
            bool downloadFinished);
  void Sync(std::vector<BC::Proto::BlockHashTy> &hashes);
  void setMode(EBlockPipelineMode mode) { Pipeline_->setMode(mode); }
  // The peer downloads no more: back to the live mode, unless others still do
  void leaveSyncMode(Peer *source);

  // API
  void enumeratePeers(std::function<void(Peer*)> callback) {
    for (auto peer: Peers) {
      PeerPtr ptr(*peer.second);
      if (ptr.get())
        callback(ptr.get());
    }
  }

private:
  bool StartTcpServer(HostAddress, const char *name, aioObject **socket, aioAcceptCb callback);
  void connectSeedAddresses(std::chrono::time_point<std::chrono::steady_clock> now, bool hasConnectedPeers);
  void buildBlockLocator(xvector<BC::Proto::BlockHashTy> &hashes, BC::Common::BlockIndex *start);

  bool connectPeerToBlockSource(Peer *peer, BlockSource *current, BlockSource *next, bool isProducer);
  bool switchBlockSource(Peer *peer, BlockSource *current);
  void disconnectPeerFromBlockSource(Peer *peer, intrusive_ptr<BlockSource> &current);

  // scheduleBlocksDownload - schedule for download next portion of blocks
  //   @param slave: source of blocks
  bool scheduleBlocksDownload(Peer *slave);
};

}
}

static inline void serializeJson(xmstream &stream, const BC::Network::Peer &peer) { peer.serializeJson(stream); }
