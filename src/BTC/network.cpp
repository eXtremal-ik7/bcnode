// Copyright (c) 2020 Ivan K.
// Copyright (c) 2020 The BCNode developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include "network.h"
#include "common/blockDataBase.h"
#include "common/smallStream.h"
#include "db/storage.h"
#include <asyncio/socket.h>
#include <cstring>

namespace BC {
namespace Network {

const std::unordered_map<std::string_view, Peer::MessageTy> Peer::MessageTypeMap_ = {
  {"addr", Peer::MessageTy::addr},
  {"block", Peer::MessageTy::block},
  {"getaddr", Peer::MessageTy::getaddr},
  {"getblocks", Peer::MessageTy::getblocks},
  {"getdata", Peer::MessageTy::getdata},
  {"getheaders", Peer::MessageTy::getheaders},
  {"headers", Peer::MessageTy::headers},
  {"inv", Peer::MessageTy::inv},
  {"notfound", Peer::MessageTy::notfound},
  {"ping", Peer::MessageTy::ping},
  {"pong", Peer::MessageTy::pong},
  {"reject", Peer::MessageTy::reject},
  {"tx", Peer::MessageTy::tx},
  {"verack", Peer::MessageTy::verack},
  {"version", Peer::MessageTy::version}
};

constexpr const char *Peer::messageName(MessageTy type)
{
  constexpr const char *names[] = {
    "unknown",
    "addr",
    "block",
    "getaddr",
    "getblocks",
    "getdata",
    "getheaders",
    "headers",
    "inv",
    "notfound",
    "ping",
    "pong",
    "reject",
    "tx",
    "verack",
    "version"
  };

  return names[static_cast<unsigned>(type)];
}

std::atomic<unsigned> Peer::ActiveThreads_= 0;

tbb::concurrent_queue<Peer::InternalMessage*> Peer::MessageQueue_;

void Peer::socketDestructorCb(aioObjectRoot*, void *arg) { delete static_cast<Peer*>(arg); }
void Peer::eventDestructorCb(aioUserEvent*, void *arg) { objectDecrementReference(btcSocketHandle(static_cast<Peer*>(arg)->Socket), 1); }
void Peer::blockDownloadCb(aioUserEvent*, void *arg) { static_cast<Peer*>(arg)->ParentNode->Sync(static_cast<Peer*>(arg)); }
void Peer::pingEventCb(aioUserEvent*, void *arg) { static_cast<Peer*>(arg)->ping(); }


Peer::Peer(BlockInMemoryIndex &blockIndex,
           BC::Common::ChainParams &chainParams,
           BC::DB::Storage &storage,
           Node *node, asyncBase *base,
           unsigned threadsNum,
           unsigned workerTimeThreadsNum,
           HostAddress address,
           aioObject *object,
           const char *name) :
  BlockIndex_(blockIndex),
  ChainParams_(chainParams),
  Storage_(storage),
  Address(address),
  Name(name),
  ParentNode(node),
  Base(base),
  Socket(nullptr),
  ThreadsNum_(threadsNum),
  WorkerThreadsNum_(workerTimeThreadsNum)
{
  unsigned numberOfMessages = static_cast<unsigned>(MessageTy::last);
  ReceivedBytes_.reset(new uint64_t[ThreadsNum_]);
  SentBytes_.reset(new std::atomic<uint64_t>[ThreadsNum_]());
  ReceivedCommands_.reset(new uint64_t[ThreadsNum_ * numberOfMessages]);
  SentCommands_.reset(new std::atomic<uint64_t>[ThreadsNum_ * numberOfMessages]());
  memset(ReceivedBytes_.get(), 0, sizeof(uint64_t)*ThreadsNum_);
  memset(ReceivedCommands_.get(), 0, sizeof(uint64_t)*ThreadsNum_*numberOfMessages);

  aioObject *peerSocket = nullptr;
  if (!object) {
    socketTy socketFd = socketCreate(AF_INET, SOCK_STREAM, IPPROTO_TCP, 1);
    HostAddress localAddress;
    localAddress.family = AF_INET;
    localAddress.ipv4 = INADDR_ANY;
    localAddress.port = 0;
    if (socketBind(socketFd, &localAddress) != 0) {
      socketClose(socketFd);
      return;
    }

    peerSocket = newSocketIo(Base, socketFd);
    Incoming = false;
  } else {
    peerSocket = object;
    Incoming = true;
  }

  Socket = btcSocketNew(Base, peerSocket);
  blockDownloadEvent = newUserEvent(Base, 0, blockDownloadCb, this);
  pingEvent = newUserEvent(Base, 0, pingEventCb, this);

  btcSocketSetMagic(Socket, ChainParams_.magic);
  objectSetDestructorCb(btcSocketHandle(Socket), socketDestructorCb, this);
  objectIncrementReference(btcSocketHandle(Socket), 2);
  eventSetDestructorCb(blockDownloadEvent, eventDestructorCb, this);
  eventSetDestructorCb(pingEvent, eventDestructorCb, this);
}

Peer::~Peer()
{
  std::vector<BC::Proto::BlockHashTy> hashes;
  uint32_t sub = 0x10;
  bool downloadActive = (blockDownloading.fetch_add(sub) & 0xF) == 2;
  if (downloadActive) {
    for (auto &hash: ScheduledToDownload_)
      hashes.push_back(hash);
  }

  blockDownloading.fetch_sub(sub);
  if (downloadActive)
    ParentNode->setMode(EBlockPipelineMode::Live);
  if (!hashes.empty())
    ParentNode->Sync(hashes);

  if (IsConnected.load(std::memory_order_acquire))
    LOG_F(WARNING, "Peer %s is disconnected", Name.c_str());
}

void Peer::start()
{
  if (Incoming)
    onConnect(aosSuccess);
  else
    aioConnect(btcGetPlainSocket(Socket), &Address, 5*1000000, onConnectCb, this);
}

void Peer::sendMessage(MessageTy type, void *data, size_t size)
{
  aioBtcSend(Socket, messageName(type), data, size, afNone, 0, nullptr, nullptr);
  // The pipeline relay callback sends from the connect thread, whose default id aliases worker0's slot
  unsigned numberOfMessages = static_cast<unsigned>(MessageTy::last);
  unsigned commandId = static_cast<unsigned>(type);
  SentCommands_[GetWorkerThreadId()*numberOfMessages + commandId].fetch_add(1, std::memory_order_relaxed);
  SentBytes_[GetWorkerThreadId()].fetch_add(size + (4+12+4+4), std::memory_order_relaxed);
}

void Peer::onConnect(AsyncOpStatus status)
{
  if (status != aosSuccess) {
    ParentNode->RemovePeer(this);
    return;
  }

  // Send version message
  BC::Proto::CMessageVersion msg;
  msg.Version = BC::Configuration::ProtocolVersion;
  msg.Services = 1; // NODE
  msg.Timestamp = static_cast<uint64_t>(time(nullptr));
  msg.AddrRecv.Services = 0;
  msg.AddrRecv.setIpv4(0);
  msg.AddrRecv.Port = 0;
  msg.AddrFrom.Services = BC::Configuration::ServicesEnabled;
  msg.AddrFrom.reset();
  msg.AddrFrom.Port = 0;
  msg.Nonce = ParentNode->localHostNonce();
  msg.UserAgent = BC::Configuration::UserAgent;
  msg.StartHeight = BlockIndex_.best()->Height;
  // From the config, not from the mempool switching on after sync: Core reads the flag once, so the
  // peers connected during sync would never announce a transaction
  msg.Relay = ParentNode->mempoolEnabled();

  SmallStream<16384> stream;
  BC::serialize(stream, msg);
  sendMessage(MessageTy::version, stream.data(), stream.sizeOf());
  aioBtcRecv(Socket, Command, ReceiveStream, Limit, afNone, ConnectTimeout, onMessageCb, this);
}

void Peer::onMessage(AsyncOpStatus status)
{
  if (status != aosSuccess) {
    ParentNode->RemovePeer(this);
    return;
  }

  bool result = true;
  bool heavyOperation = false;
  bool heavyOperationStarted = false;
  unsigned numberOfMessages = static_cast<unsigned>(MessageTy::last);
  // A name of 12 characters fills the field and has no terminating NUL
  auto known = MessageTypeMap_.find(std::string_view(Command, strnlen(Command, sizeof(Command))));
  MessageTy command = known != MessageTypeMap_.end() ? known->second : MessageTy::unknown;

  // Update receive statistics
  unsigned commandId = static_cast<unsigned>(command);
  ReceivedCommands_[GetWorkerThreadId()*numberOfMessages + commandId]++;
  ReceivedBytes_[GetWorkerThreadId()] += ReceiveStream.sizeOf() + (4+12+4+4);

  switch (command) {
    // "real time" operations
    case MessageTy::addr :
      result = callHandler<BC::Proto::CMessageAddr>("addr", &Peer::onAddr);
      break;
    case MessageTy::getaddr :
      result = callHandlerEmpty(&Peer::onGetAddr);
      break;
    case MessageTy::getheaders :
      result = callHandler<BC::Proto::CMessageGetHeaders>("getheaders", &Peer::onGetHeaders);
      break;
    case MessageTy::inv :
      result = callHandler<BC::Proto::CMessageInv>("inv", &Peer::onInv);
      break;
    case MessageTy::notfound :
      result = callHandler<BC::Proto::CMessageInv>("notfound", &Peer::onNotFound);
      break;
    case MessageTy::tx : {
      // No mempool to take it, or longer than its policy passes: dropped unparsed
      if (!ParentNode->mempoolEnabled() || ReceiveStream.sizeOf() > BC::Common::maxStandardTxSize()) {
        if (ParentNode->mempoolEnabled())
          ParentNode->txRelay().dropUnparsed();
        aioBtcRecv(Socket, Command, ReceiveStream, Limit, afNone, 0, onMessageCb, this);
        break;
      }
      // One allocation, as for headers: the mempool keeps it as it is
      size_t unpackedSize = 0;
      BC::Proto::CTransaction *tx = BC::unpack2<BC::Proto::CTransaction>(ReceiveStream, &unpackedSize);
      bool accepted = tx && !ReceiveStream.remaining();
      aioBtcRecv(Socket, Command, ReceiveStream, Limit, afNone, 0, onMessageCb, this);
      if (accepted) {
        result = onTx(tx, unpackedSize);
      } else {
        LOG_F(INFO, "Peer %s: can't unserialize tx message", Name.c_str());
        operator delete(tx);
      }
      break;
    }
    case MessageTy::ping :
      result = callHandler<BC::Proto::CMessagePing>("ping", &Peer::onPing);
      break;
    case MessageTy::pong :
      result = callHandler<BC::Proto::CMessagePong>("pong", &Peer::onPong);
      break;
    case MessageTy::reject :
      result = callHandler<BC::Proto::CMessageReject>("reject", &Peer::onReject);
      break;
    case MessageTy::verack :
      result = callHandlerEmpty(&Peer::onVerAck);
      break;
    case MessageTy::version :
      result = callHandler<BC::Proto::CMessageVersion>("version", &Peer::onVersion);
      break;

    // CPU bound operation
    case MessageTy::getblocks :
      result = startHeavyOperation(&heavyOperation, &heavyOperationStarted) ?
        callHandler<BC::Proto::CMessageGetBlocks>("getblocks", &Peer::onGetBlocks) :
        pushInternalMessage<BC::Proto::CMessageGetBlocks>("getblocks", MessageTy::getblocks);
      break;
    case MessageTy::getdata :
      result = startHeavyOperation(&heavyOperation, &heavyOperationStarted) ?
        callHandler<BC::Proto::CMessageGetData>("getdata", &Peer::onGetData) :
        pushInternalMessage<BC::Proto::CMessageGetData>("getdata", MessageTy::getdata);
      break;

    // Special handlers
    case MessageTy::block : {
      // Take serialized block from receive stream
      size_t msize = ReceiveStream.capacity();
      size_t size = ReceiveStream.sizeOf();
      void *data = nullptr;
      if (msize > size*2) {
        // ReceiveStream have too big buffer, allocate memory for serialized block data and call memcpy
        msize = size;
        data = operator new(size);
        memcpy(data, ReceiveStream.data(), size);
      } else {
        // Capture ReceiveStream buffer
        data = ReceiveStream.capture();
      }

      // (async) Receive next message
      aioBtcRecv(Socket, Command, ReceiveStream, Limit, afNone, 0, onMessageCb, this);

      // Defer block deserialization to a worker, outside the receive callback.
      if (startHeavyOperation(&heavyOperation, &heavyOperationStarted))
        onBlockData(data, size, msize, std::chrono::steady_clock::now());
      else
        MessageQueue_.push(new InternalMessage(this, MessageTy::block, data, size, msize));

      break;
    }

    case MessageTy::headers : {
      bool inlineProcessing = startHeavyOperation(&heavyOperation, &heavyOperationStarted);
      size_t unpackedSize = 0;
      BC::Proto::CMessageHeaders *unpacked = BC::unpack2<BC::Proto::CMessageHeaders>(ReceiveStream, &unpackedSize);
      bool accepted = unpacked && !ReceiveStream.remaining();

      // Counted before the next message can be read: last point where messages of this peer are
      // still ordered, and the marker behind must not finish the source while this batch waits
      HeadersMessageToken token = accepted ? HeadersMessageToken(intrusive_ptr<BlockSource>(BlockSource_)) : HeadersMessageToken();
      aioBtcRecv(Socket, Command, ReceiveStream, Limit, afNone, 0, onMessageCb, this);

      if (!accepted) {
        LOG_F(ERROR, "Peer %s: can't unserialize headers message", Name.c_str());
        operator delete(unpacked);
      } else if (inlineProcessing) {
        onHeaders(*unpacked, std::move(token));
        operator delete(unpacked);
      } else {
        InternalMessage *internalMsg = new InternalMessage(this, MessageTy::headers, unpacked, unpackedSize, 0);
        internalMsg->HeadersToken = std::move(token);
        MessageQueue_.push(internalMsg);
      }

      break;
    }

    // Unknown command
    default:
      LOG_F(INFO, "Ignore command %.12s from %s", Command, Name.c_str());
      aioBtcRecv(Socket, Command, ReceiveStream, Limit, afNone, 0, onMessageCb, this);
      break;
  }

  finishHeavyOperation(heavyOperation, heavyOperationStarted);

  if (!result)
    ParentNode->RemovePeer(this);
}

void Peer::processMessageQueue()
{
  InternalMessage *internalMsg = nullptr;
  while (MessageQueue_.try_pop(internalMsg)) {
    Peer *peer = internalMsg->Source.get();
    switch (internalMsg->Type) {
      // CPU bound operation
      case MessageTy::getblocks :
        peer->onGetBlocks(*static_cast<BC::Proto::CMessageGetBlocks*>(internalMsg->Data));
        break;
      case MessageTy::getdata :
        peer->onGetData(*static_cast<BC::Proto::CMessageGetData*>(internalMsg->Data));
        break;

      // Special handlers
      case MessageTy::block : {
        void *data = internalMsg->Data;
        internalMsg->Data = nullptr;
        peer->onBlockData(data, internalMsg->Size, internalMsg->MemorySize, internalMsg->Time);
        break;
      }
      case MessageTy::headers :
        peer->onHeaders(*static_cast<BC::Proto::CMessageHeaders*>(internalMsg->Data), std::move(internalMsg->HeadersToken));
        break;

      default :
        LOG_F(ERROR, "Unknown internal message type %u", static_cast<unsigned>(internalMsg->Type));
        break;
    }

    delete internalMsg;
  }
}

void Peer::onVersion(BC::Proto::CMessageVersion &version)
{
  if (version.Nonce == ParentNode->localHostNonce()) {
    LOG_F(INFO, "Connect to ourself detected");
    ParentNode->RemovePeer(this);
    return;
  }

  StartHeight = version.StartHeight;
  ProtocolVersion = version.Version;
  Services = version.Services;
  Relay_ = version.Relay;
  UserAgent_ = version.UserAgent;

  VersionReceived.store(true, std::memory_order_release);
  finishHandshake();

  LOG_F(INFO, "Received version message from %s; user agent: %s, protocol: %u, start height: %u, relay: %u", Name.c_str(), version.UserAgent.c_str(), version.Version, StartHeight.load(), static_cast<unsigned>(Relay_));
  sendMessage(MessageTy::verack, nullptr, 0);
}

void Peer::onVerAck()
{
  VerackReceived.store(true, std::memory_order_release);
  finishHandshake();
}

void Peer::finishHandshake()
{
  if (VersionReceived.load(std::memory_order_acquire) &&
      VerackReceived.load(std::memory_order_acquire)) {
    bool expected = false;
    if (IsConnected.compare_exchange_strong(expected, true, std::memory_order_acq_rel))
      ParentNode->OnPeerConnected(this);
  }
}

void Peer::onGetAddr()
{
  ParentNode->OnGetAddr(this);
}

void Peer::onAddr(BC::Proto::CMessageAddr &addr)
{
  LOG_F(WARNING, "Ignore addr message with %zu elements", addr.AddrList.size());
}

void Peer::onHeaders(BC::Proto::CMessageHeaders &headers, HeadersMessageToken &&token)
{
  if (!headerChainHeight.isNull() && !headers.Headers.empty() && headers.Headers[0].Header.HashPrevBlock != headerChainHeight) {
    // Dropped message: the token returns its accounting to the block source
    LOG_F(INFO, "%s: invalid header sequence received", Name.c_str());
    return;
  } else {
    auto now = std::chrono::steady_clock::now();
    auto interval = std::chrono::duration_cast<std::chrono::milliseconds>(now - HeaderDownloadingStartTime_).count();
    HeaderDownloadingStartTime_ = TimeUnknown;
    ParentNode->Sync(this, headers.Headers, static_cast<unsigned>(interval), std::move(token));
  }
}

void Peer::onGetHeaders(BC::Proto::CMessageGetHeaders &getheaders)
{
  BC::Proto::CMessageHeaders headers;
  for (const auto &hash: getheaders.BlockLocatorHashes) {
    auto It = BlockIndex_.blockIndex().find(hash);
    if (It != BlockIndex_.blockIndex().end()) {
      unsigned counter = 0;
      BC::Common::BlockIndex *index = It->second;
      index = index->Next;
      while (index && counter < 2000) {
        if (index->Header.GetHash() == getheaders.HashStop)
          break;
        BC::Proto::CBlockHeaderNet header;
        // TODO: don't copy header!
        header.Header = index->Header;
        headers.Headers.emplace_back(std::move(header));
        index = index->Next;
        counter++;
      }

      break;
    }
  }

  // The first entry sizes the whole batch; per-entry drift (auxpow, prime multiplier) is covered by the slack or stream growth
  xmstream stream(!headers.Headers.empty() ? BTC::getSerializedSize(headers.Headers.front()) * headers.Headers.size() + 256 : 64);
  BC::serialize(stream, headers);
  sendMessage(MessageTy::headers, stream.data(), stream.sizeOf());
}

void Peer::onGetBlocks(BC::Proto::CMessageGetBlocks &getblocks)
{
  BC::Proto::CMessageInv inv;
  BC::Proto::CMessageInv inv2;
  for (const auto &hash: getblocks.BlockLocatorHashes) {
    auto It = BlockIndex_.blockIndex().find(hash);
    if (It != BlockIndex_.blockIndex().end()) {
      unsigned counter = 0;
      BC::Common::BlockIndex *index = It->second;
      index = index->Next;
      while (index && counter < 500) {
        if (index->Header.GetHash() == getblocks.HashStop)
          break;
        BC::Proto::CInventoryVector iv;
        iv.Type = BC::Common::hasWitness() ? BC::Proto::CInventoryVector::MSG_WITNESS_BLOCK : BC::Proto::CInventoryVector::MSG_BLOCK;
        iv.Hash = index->Header.GetHash();
        inv.Inventory.emplace_back(iv);
        index = index->Next;
        counter++;
      }
      break;
    }
  }

  xmstream stream(inv.Inventory.size()*36 + 16);
  BC::serialize(stream, inv);
  sendMessage(MessageTy::inv, stream.data(), stream.sizeOf());
}

void Peer::onGetData(BC::Proto::CMessageGetData &getdata)
{
  auto handler = [this](void *data, size_t size) {
    sendMessage(MessageTy::block, data, size);
  };

  {
    BlockSearcher searcher(Storage_.blockDb(), handler, [this](){ postQuitOperation(Base); });
    for (const auto &inv: getdata.Inventory) {
      if (inv.Type == BC::Proto::CInventoryVector::MSG_BLOCK || inv.Type == BC::Proto::CInventoryVector::MSG_WITNESS_BLOCK) {
        // TODO: don't send witness data on MSG_BLOCK request
        searcher.add(BlockIndex_, inv.Hash);
      } else {
        // Other data types not supported now
      }
    }
  }

  if (ProtocolVersion == 70001) {
    SmallStream<16384> stream;
    BC::Proto::CMessageInv inv;
    inv.Inventory.resize(1);
    inv.Inventory[0].Type = BC::Common::hasWitness() ? BC::Proto::CInventoryVector::MSG_WITNESS_BLOCK : BC::Proto::CInventoryVector::MSG_BLOCK;
    inv.Inventory[0].Hash = BlockIndex_.best()->Header.GetHash();
    BC::serialize(stream, inv);
    sendMessage(MessageTy::inv, stream.data(), stream.sizeOf());
  }
}

void Peer::onPing(BC::Proto::CMessagePing &ping)
{
  SmallStream<16384> stream;
  BC::Proto::CMessagePong outMsg;
  outMsg.Nonce = ping.Nonce;
  BC::serialize(stream, outMsg);
  sendMessage(MessageTy::pong, stream.data(), stream.sizeOf());
}

void Peer::onPong(BC::Proto::CMessagePong &pong)
{
  if (pong.Nonce == PingLastNonce_) {
    auto now = std::chrono::steady_clock::now();
    auto diff = std::chrono::duration_cast<std::chrono::milliseconds>(now - PingStartTime_).count();
    PingStartTime_ = TimeUnknown;
    PingIteration_ = 0;
    if (diff > 0) {
      PingTimes_[PingTimesIdx_++ % PingTimes_.size()] = static_cast<unsigned>(diff);

      if (enterEventScope()) {
        if (BlockSource_.get())
          userEventStartTimer(pingEvent, 3*1000000, 1);
        else
          userEventStartTimer(pingEvent, 60*1000000, 1);
        leaveEventScope();
      }
    }
  }
}

void Peer::onInv(BC::Proto::CMessageInv &inv)
{
  BC::Proto::CMessageGetData getBlocks;
  xvector<BC::Proto::TxHashTy> txids;
  for (const auto &element: inv.Inventory) {
    switch (element.Type) {
      case BC::Proto::CInventoryVector::ERROR :
        LOG_F(WARNING, "Peer %s send error: %s", Name.c_str(), element.Hash.getHexLE().c_str());
        break;
      case BC::Proto::CInventoryVector::MSG_TX :
      case BC::Proto::CInventoryVector::MSG_WITNESS_TX :
        txids.emplace_back(element.Hash);
        break;
      case BC::Proto::CInventoryVector::MSG_BLOCK :
      case BC::Proto::CInventoryVector::MSG_WITNESS_BLOCK : {
        // A started data write suppresses another download; it does not make the data readable.
        auto it = BlockIndex_.blockIndex().find(element.Hash);
        if (it == BlockIndex_.blockIndex().end() || !it->second->hasFlags(BFDataWriteStarted)) {
          BC::Proto::CInventoryVector iv;
          iv.Type = BC::Common::hasWitness() ? BC::Proto::CInventoryVector::MSG_WITNESS_BLOCK : BC::Proto::CInventoryVector::MSG_BLOCK;
          iv.Hash = element.Hash;
          getBlocks.Inventory.emplace_back(iv);
        }
        break;
      }
      case BC::Proto::CInventoryVector::MSG_FILTERED_BLOCK :
        break;
      case BC::Proto::CInventoryVector::MSG_CMPCT_BLOCK :
        break;

    }
  }

  if (!getBlocks.Inventory.empty())
    getData(getBlocks);
  // Dropped by the relay until the mempool switches on
  if (!txids.empty() && ParentNode->mempoolEnabled())
    ParentNode->txRelay().receiveInv(this, std::move(txids));
}

void Peer::onNotFound(BC::Proto::CMessageInv &notfound)
{
  xvector<BC::Proto::TxHashTy> txids;
  for (const auto &element: notfound.Inventory) {
    if (element.Type == BC::Proto::CInventoryVector::MSG_TX || element.Type == BC::Proto::CInventoryVector::MSG_WITNESS_TX)
      txids.emplace_back(element.Hash);
  }
  if (!txids.empty() && ParentNode->mempoolEnabled())
    ParentNode->txRelay().receiveNotFound(this, std::move(txids));
}

// False disconnects the peer, Core's Misbehaving for a transaction no block may hold
bool Peer::onTx(BC::Proto::CTransaction *tx, size_t size)
{
  if (ParentNode->txRelay().receiveTx(this, tx, size))
    return true;
  LOG_F(WARNING, "Peer %s: a transaction fails the mandatory script flags", Name.c_str());
  return false;
}

// Always with witness where the coin has it: a transaction without its witness has another
// wtxid and cannot be checked
void Peer::requestTransactions(const xvector<BC::Proto::TxHashTy> &txids)
{
  // Core's MAX_GETDATA_SZ
  constexpr size_t MaxGetDataSize = 1000;
  for (size_t offset = 0; offset < txids.size(); offset += MaxGetDataSize) {
    const size_t count = std::min(MaxGetDataSize, txids.size() - offset);
    BC::Proto::CMessageGetData getdata;
    getdata.Inventory.resize(count);
    for (size_t i = 0; i < count; i++) {
      getdata.Inventory[i].Type = BC::Common::hasWitness() ? BC::Proto::CInventoryVector::MSG_WITNESS_TX : BC::Proto::CInventoryVector::MSG_TX;
      getdata.Inventory[i].Hash = txids[offset + i];
    }
    getData(getdata);
  }
}

void Peer::onBlockData(void *data, size_t size, size_t memorySize, std::chrono::time_point<std::chrono::steady_clock> receivedTime)
{
  // Header only: it is all the download bookkeeping needs and it names the index
  BC::Proto::CBlockHeader header;
  {
    xmstream stream(data, size);
    if (!unserializeAndCheck(stream, header)) {
      LOG_F(ERROR, "Peer %s: can't unserialize block", Name.c_str());
      operator delete(data);
      return;
    }
  }

  BC::Proto::BlockHashTy hash = header.GetHash();

  uint32_t sub = 0x10;
  bool scheduledBlock = false;
  if ((blockDownloading.fetch_add(sub) & 0xF) == 2) {
    if (ScheduledToDownload_.count(hash)) {
      scheduledBlock = true;
      if (++receivedBlocks == ScheduledToDownload_.size())
        sub = 0x12;
    }
  }

  // All scheduled handlers enter the sync mode before dropping their in-flight count. Therefore the
  // handler that observes zero below is also the last one that can precede the final switch to live.
  if (scheduledBlock)
    ParentNode->setMode(EBlockPipelineMode::Sync);
  bool downloadFinished = (blockDownloading.fetch_sub(sub) - sub) == 0;
  if (downloadFinished && scheduledBlock) {
    // No concurrency here
    auto interval = std::chrono::duration_cast<std::chrono::milliseconds>(receivedTime - BlockDownloadingStartTime_).count();
    BlockDownloadingStartTime_ = TimeUnknown;
    if (interval > 0)
      DownloadTimes_[DownloadTimesIdx_++ % AvgWindowSize] = static_cast<unsigned>(interval);
  }

  ParentNode->Sync(this, hash, data, size, memorySize, scheduledBlock, downloadFinished);
}

void Peer::onReject(BC::Proto::CMessageReject &reject)
{
  LOG_F(WARNING, "Reject message: %s; reason: %s", reject.Message.c_str(), reject.Reason.c_str());
}

void Peer::downloadHeaders(xvector<BC::Proto::BlockHashTy> &&blockLocator, const BC::Proto::BlockHashTy &hashStop)
{
  SmallStream<16384> stream;
  BC::Proto::CMessageGetHeaders msg;
  // TODO: set correct version
  msg.Version = 70015;
  msg.BlockLocatorHashes = blockLocator;
  msg.HashStop = hashStop;
  BC::serialize(stream, msg);

  // A full locator opens a new cycle: the peer picks which of its hashes to continue from, so the
  // answer has nothing to be checked against and the previous cycle's value must go
  if (blockLocator.size() == 1)
    headerChainHeight = blockLocator[0];
  else
    headerChainHeight.setNull();

  sendMessage(MessageTy::getheaders, stream.data(), stream.sizeOf());
  HeaderDownloadingStartTime_ = std::chrono::steady_clock::now();
}

void Peer::getData(const BC::Proto::CMessageGetData &getdata)
{
  xmstream stream(getdata.Inventory.size()*36 + 16);
  BC::serialize(stream, getdata);
  sendMessage(MessageTy::getdata, stream.data(), stream.sizeOf());
}

void Peer::inv(const xvector<BC::Proto::BlockHashTy> &hashes)
{
  BC::Proto::CMessageInv inv;
  inv.Inventory.resize(hashes.size());
  for (size_t i = 0, ie = hashes.size(); i < ie; i++) {
    inv.Inventory[i].Type = BC::Common::hasWitness() ? BC::Proto::CInventoryVector::MSG_WITNESS_BLOCK : BC::Proto::CInventoryVector::MSG_BLOCK;
    inv.Inventory[i].Hash = hashes[i];
  }

  SmallStream<16384> stream;
  BC::serialize(stream, inv);
  sendMessage(MessageTy::inv, stream.data(), stream.sizeOf());
}

bool Peer::startDownloadBlocks()
{
  uint32_t zero = 0;
  if (blockDownloading.compare_exchange_strong(zero, 1)) {
    receivedBlocks = 0;
    return true;
  } else {
    return false;
  }
}

bool Peer::fetchQueuedBlocks(xvector<BC::Proto::BlockHashTy> &hashes)
{
  uint32_t sub = 0x10;
  if ((blockDownloading.fetch_add(sub) & 0xF) == 2) {
    for (auto &hash: ScheduledToDownload_) {
      auto index = BlockIndex_.blockIndex().find(hash);
      // Do not retry a download once a writer has started attaching its data.
      if (index == BlockIndex_.blockIndex().end() || !index->second->hasFlags(BFDataWriteStarted))
        hashes.emplace_back(hash);
    }
  }

  return ((blockDownloading.fetch_sub(sub) - sub) == 0);
}

void Peer::scheduleBlocksDownload(uint64_t usTimeout)
{
  if (!enterEventScope())
    return;
  userEventStartTimer(blockDownloadEvent, usTimeout, 1);
  leaveEventScope();
}

void Peer::downloadBlocks(std::vector<BC::Proto::BlockHashTy> &hashes)
{
  ScheduledToDownload_.clear();
  BC::Proto::CMessageGetData msg;
  for (const auto &hash: hashes) {
    ScheduledToDownload_.insert(hash);
    BC::Proto::CInventoryVector inv;
    inv.Type = BC::Common::hasWitness() ? BC::Proto::CInventoryVector::MSG_WITNESS_BLOCK : BC::Proto::CInventoryVector::MSG_BLOCK;
    inv.Hash = hash;
    msg.Inventory.emplace_back(inv);
  }

  receivedBlocks = 0;
  LastBatchSize_ = hashes.size();

  blockDownloading.fetch_add(1);
  xmstream stream(msg.Inventory.size()*36 + 16);
  BC::serialize(stream, msg);

  BlockDownloadingStartTime_ = std::chrono::steady_clock::now();
  sendMessage(MessageTy::getdata, stream.data(), stream.sizeOf());
}

void Peer::cancelDownloadBlocks()
{
  blockDownloading = 0;
  ParentNode->setMode(EBlockPipelineMode::Live);
}

void Peer::ping()
{
  SmallStream<16384> stream;
  PingLastNonce_ = static_cast<uint64_t>(rand());

  BC::Proto::CMessagePing outMsg;
  outMsg.Nonce = PingLastNonce_;
  BC::serialize(stream, outMsg);

  sendMessage(MessageTy::ping, stream.data(), stream.sizeOf());
  PingStartTime_ = std::chrono::steady_clock::now();
}

bool Peer::isAlive()
{
  auto now = std::chrono::steady_clock::now();
  auto pingTime = std::chrono::duration_cast<std::chrono::seconds>(now - PingStartTime_).count();
  auto headerTime = std::chrono::duration_cast<std::chrono::seconds>(now - HeaderDownloadingStartTime_).count();
  auto blockTime = std::chrono::duration_cast<std::chrono::seconds>(now - BlockDownloadingStartTime_).count();

  // Check ping responses
  bool result = true;
  if (pingTime >= PingResponseTimeoutInSeconds) {
    if (++PingIteration_ < 4) {
      ping();
    } else {
      result = false;
      LOG_F(WARNING, "peer %s ping response timeout", Name.c_str());
    }
  }

  if (headerTime >= HeadersResponseTimeoutInSeconds) {
    result = false;
    LOG_F(WARNING, "peer %s getheaders response timeout", Name.c_str());
  }

  if (blockTime >= BlockDownloadingTimeoutInSeconds) {
    result = false;
    LOG_F(WARNING, "peer %s block downloading timeout", Name.c_str());
  }

  return result;
}

void Peer::serializeJson(xmstream &stream) const
{
  stream.write('{');
  ::serializeJson(stream, "address", Name); stream.write(',');
  ::serializeJson(stream, "version", ProtocolVersion); stream.write(',');
  ::serializeJson(stream, "userAgent", UserAgent_); stream.write(',');
  ::serializeJson(stream, "services", Services); stream.write(',');
  ::serializeJson(stream, "latency", averagePing()); stream.write(',');
  ::serializeJson(stream, "sentBytes", receivedBytes()); stream.write(',');
  ::serializeJson(stream, "receivedBytes", sentBytes()); stream.write(',');
  stream.write("\"receivedCommands\": [");
  for (unsigned i = 1; i < static_cast<unsigned>(MessageTy::last); i++) {
    if (i != 1)
      stream.write(',');
    stream.write('{');
    ::serializeJson(stream, "name", messageName(static_cast<MessageTy>(i))); stream.write(',');
    ::serializeJson(stream, "value", receivedMessages(static_cast<MessageTy>(i)));
    stream.write('}');
  }
  stream.write("],");
  stream.write("\"sentCommands\": [");
  for (unsigned i = 1; i < static_cast<unsigned>(MessageTy::last); i++) {
    if (i != 1)
      stream.write(',');
    stream.write('{');
    ::serializeJson(stream, "name", messageName(static_cast<MessageTy>(i))); stream.write(',');
    ::serializeJson(stream, "value", sentMessages(static_cast<MessageTy>(i)));
    stream.write('}');
  }
  stream.write("]");
  stream.write('}');
}

void Node::AddPeer(const HostAddress &address, const char *name, aioObject *object)
{
  if (!object && ++OutgoingConnections_ > OutgoingConnectionsLimit_) {
    LOG_F(WARNING, "Can't connect to %s: outgoing connections limit exceeded", name);
    --OutgoingConnections_;
    return;
  } else if (object && ++IncomingConnections_ > IncomingConnectionsLimit_) {
    LOG_F(WARNING, "Can't connect to %s: incoming connections limit exceeded", name);
    --IncomingConnections_;
    deleteAioObject(object);
    return;
  }

  AtomicPeerPtr *ptr = new AtomicPeerPtr;
  auto It = Peers.insert(std::make_pair(address, ptr));
  if (!It.second) {
    delete ptr;
    ptr = It.first->second;
  }

  Peer *rawPeer = new Peer(*BlockIndex_, *ChainParams_, *Storage_, this, Base, ThreadsNum_, WorkerThreadsNum_, address, object, name);
  if (!rawPeer->Socket) {
    // Only the outgoing path binds a local port; without a socket the peer has nothing to unwind
    LOG_F(ERROR, "Can't create outgoing socket for %s", name);
    --OutgoingConnections_;
    delete rawPeer;
    return;
  }

  PeerPtr peer(rawPeer);
  if (!ptr->compare_and_exchange(nullptr, peer.get())) {
    // Address is taken by a live peer; give the connection slot back, it was never used
    if (object)
      --IncomingConnections_;
    else
      --OutgoingConnections_;
    peer.get()->deleteEvents();
    btcSocketDelete(peer.get()->Socket);
    return;
  }

  peer.get()->start();
}

void Node::connectSeedAddresses(std::chrono::time_point<std::chrono::steady_clock> now)
{
  for (auto &seed: Seeds_) {
    auto It = Peers.find(seed.Address);
    if (It != Peers.end()) {
      PeerPtr peer(*It->second);
      if (peer.get()) {
        // Only a finished handshake clears the count: a connect still in flight is a peer too, and
        // clearing for it retries a silent address every other pass for good
        if (peer.get()->IsConnected.load(std::memory_order_acquire))
          seed.Attempts = 0;
        continue;
      }
    }

    // No slot: the address waits with its attempt uncounted, AddPeer has only a warning for it
    if (now < seed.NextAttempt || OutgoingConnections_ >= OutgoingConnectionsLimit_)
      continue;

    // 4, 8, 16, 32, 64 seconds: an address that never answers must not spin the connect path
    seed.NextAttempt = now + std::chrono::seconds(4 << std::min(seed.Attempts, 4u));
    // A failed connect leaves no line of its own: this one stands for the whole series
    if (seed.Attempts++ == 1)
      LOG_F(WARNING, "No connection to %s, retrying without further notice", seed.Name.c_str());
    AddPeer(seed.Address, seed.Name.c_str(), nullptr);
  }
}

void Node::RemovePeer(Peer *peer)
{
  if (peer->Deleted_++ == 0) {
    // Without a finished handshake there was no peer to lose: silent addresses are retried for good
    if (peer->IsConnected.load(std::memory_order_acquire))
      LOG_F(WARNING, "Peer %s: disconnecting...", peer->Name.c_str());
    // Slot is free again: without this the limit is a ratchet and reconnects die after
    // outgoingConnectionsLimit disconnects
    if (peer->Incoming)
      --IncomingConnections_;
    else
      --OutgoingConnections_;

    intrusive_ptr<BlockSource> blockSourcePtr(peer->BlockSource_);
    if (blockSourcePtr.get())
      disconnectPeerFromBlockSource(peer, blockSourcePtr);

    peer->deleteEvents();
    TxRelay_.peerGone(peer);
    btcSocketDelete(peer->Socket);
    auto ptr = Peers[peer->Address];
    if (ptr)
      ptr->reset();
  }
}

void Node::OnPeerConnected(Peer *connectedPeer)
{
  // Sync:
  // Connect new peer to existing block source and start downloading blocks
  bool isProducerPeer = false;
  auto blockSource = BlockSources_.head(ThreadsNum_, false, isProducerPeer);
  if (blockSource.get())
    connectPeerToBlockSource(connectedPeer, nullptr, blockSource.get(), false);

  // Start latency measurement
  connectedPeer->ping();
}

void Node::OnGetAddr(Peer *peer)
{
  BC::Proto::CMessageAddr addr;

  enumeratePeers([&addr](Peer *connectedPeer) {
    BC::Proto::CNetworkAddress networkAddress;
    networkAddress.Addr.setIpv4(connectedPeer->Address.ipv4);
    networkAddress.Addr.Port = htons(connectedPeer->Address.port);
    networkAddress.Addr.Services = connectedPeer->Services;
    networkAddress.Time = static_cast<uint32_t>(time(nullptr));
    addr.AddrList.emplace_back(networkAddress);
  });

  if (!addr.AddrList.empty()) {
    LOG_F(INFO, "Peer %s: send %zu peers in addr message", peer->Name.c_str(), addr.AddrList.size());
    xmstream stream(addr.AddrList.size()*30 + 16);
    BC::serialize(stream, addr);
    peer->sendMessage(Peer::MessageTy::addr, stream.data(), stream.sizeOf());
  }
}

void Node::Start()
{
  // The verdict on a block is asynchronous now: relay happens when the pipeline connects it,
  // not when the peer thread hands it over. Blocks of a catch-up download are not relayed - they
  // never carry the flag
  Pipeline_->setRelayCallback([this](const std::vector<BC::Common::BlockIndex*> &connected) {
    enumeratePeers([&connected](Peer *peer) {
      for (const auto index: connected)
        peer->inv({index->Header.GetHash()});
    });
  });

  if (MempoolEnabled_ && !Mempool_.start(*BlockIndex_, *ChainParams_, *Storage_, Config_, &TxRelay_))
    LOG_F(ERROR, "Mempool is not started");

  Sync();
}

void Node::OnBCNodeConnection(HostAddress address, aioObject *object)
{
  char addressAsString[64];
  {
    struct in_addr a;
    a.s_addr = address.ipv4;
    snprintf(addressAsString, sizeof(addressAsString), "%s:%u", inet_ntoa(a), static_cast<unsigned>(address.port));
  }

  LOG_F(INFO, "Incoming connection from %s", addressAsString);
  AddPeer(address, addressAsString, object);
}

void Node::Sync()
{
  unsigned interval = 4*1000000;

  BC::Common::BlockIndex *best = BlockIndex_->best();
  auto now = std::chrono::steady_clock::now();
  bool hasConnectedPeers = false;
  uint32_t peersHeight = 0;
  std::vector<PeerPtr> candidatesForSync;

  connectSeedAddresses(now);

  // Released before the peer walk on purpose: peers leave the stuck source and become candidates in
  // this same pass, so a new cycle of headers starts right away
  {
    bool newSourceCreated;
    intrusive_ptr<BlockSource> activeSource = BlockSources_.head(0, false, newSourceCreated);
    if (activeSource.get() && activeSource.get()->stalled(best->Height, now)) {
      LOG_F(WARNING, "Block source made no progress for a minute, restarting headers download");
      BlockSources_.releaseBlockSource(activeSource.get());
    }
  }

  enumeratePeers([this, best, &hasConnectedPeers, &peersHeight, &candidatesForSync](Peer *peer) {
    if (!peer->isAlive()) {
      RemovePeer(peer);
      return;
    }

    // Finished source must be released, not just dropped: unreleased it keeps
    // hasActiveBlockSource() true forever. Done before the candidate check on purpose
    intrusive_ptr<BlockSource> blockSourcePtr(peer->BlockSource_);
    if (blockSourcePtr.get() && blockSourcePtr.get()->downloadFinished()) {
      if (switchBlockSource(peer, blockSourcePtr.get()))
        peer->scheduleBlocksDownload(100*1000);
      else if (!peer->BlockSource_.get())
        peer->cancelDownloadBlocks();
    }

    if (peer->IsConnected.load(std::memory_order_acquire)) {
      hasConnectedPeers = true;
      peersHeight = std::max(peersHeight, peer->StartHeight.load(std::memory_order_relaxed));
      if (!peer->BlockSource_.get() && peer->StartHeight > best->Height)
        candidatesForSync.push_back(peer);
    }
  });

  if (!BlockSources_.hasActiveBlockSource() && !candidatesForSync.empty()) {
    // Select peer with longest chain
    auto sortPredicate = [](const PeerPtr &l, const PeerPtr &r) {
      if (l.get()->StartHeight == r.get()->StartHeight)
        return l.get()->averagePing() < r.get()->averagePing();
      else
        return l.get()->StartHeight < r.get()->StartHeight;
    };

    std::sort(candidatesForSync.begin(), candidatesForSync.end(), sortPredicate);
    Peer *peerWithLongestChain = candidatesForSync.back().get();
    bool newSourceCreated = false;
    intrusive_ptr<BlockSource> blockSource = BlockSources_.head(ThreadsNum_, true, newSourceCreated);
    if (newSourceCreated) {
      if (connectPeerToBlockSource(peerWithLongestChain, nullptr, blockSource.get(), true)) {
        // Try connect all other peers to same block source
        enumeratePeers([this, &blockSource](Peer *connectedPeer) {
          connectPeerToBlockSource(connectedPeer, nullptr, blockSource.get(), false);
        });
      } else {
        BlockSources_.releaseBlockSource(blockSource.get());
      }
    }
  } else {
    if (!hasConnectedPeers)
      interval = 500*1000;
  }

  // The mempool switches on once and for good when the node has caught up: nothing to download,
  // no peer ahead by more than a block, a tip at most an hour old
  if (MempoolEnabled_ &&
      hasConnectedPeers &&
      !BlockSources_.hasActiveBlockSource() &&
      peersHeight <= best->Height + 1 &&
      static_cast<int64_t>(best->Header.Time) + 3600 >= static_cast<int64_t>(time(nullptr)))
    Mempool_.activate();

  userEventStartTimer(SyncEvent, interval, 1);
}

void Node::Sync(Peer *peer)
{
  scheduleBlocksDownload(peer);
}

void Node::Sync(Peer *currentPeer, const xvector<BC::Proto::CBlockHeaderNet> &headers, unsigned, HeadersMessageToken &&token)
{
  intrusive_ptr<BlockSource> blockSourcePtr(currentPeer->BlockSource_);
  BlockSource *blockSource = blockSourcePtr.get();
  if (!blockSource)
    return;

  if (currentPeer->IsProducerPeer_) {
    std::vector<BC::Common::BlockIndex*> indexes;
    if (headers.empty()) {
      LOG_F(INFO, "%s: headers downloading finished", currentPeer->Name.c_str());
      blockSource->setHeadersDownloadingFinished(token.consume(blockSource));
      return;
    }

    indexes.resize(headers.size());

    // Continue downloading headers
    BC::Proto::BlockHashTy hash = headers.back().Header.GetHash();
    BC::Proto::BlockHashTy hashStop;
    hashStop.setNull();
    currentPeer->downloadHeaders({hash}, hashStop);
    LOG_F(INFO, "Continue headers downloading from %s (start from %s)", currentPeer->Name.c_str(), hash.getHexLE().c_str());

    // Verify the whole message in one multi-way call. For scrypt chains this is the SIMD path;
    // every accepted index records that its work is already paid for.
    BC::Common::CheckConsensusCtx ccCtx;
    BC::Common::checkConsensusInitialize(ccCtx);
    std::vector<const BC::Proto::CBlockHeader*> headersToCheck;
    std::vector<size_t> checkPositions;
    headersToCheck.reserve(headers.size());
    checkPositions.reserve(headers.size());
    std::unique_ptr<bool[]> workValid(new bool[headers.size()]);
    BC::Proto::BlockHashTy prevHash;
    for (size_t i = 0, ie = headers.size(); i != ie; i++) {
      const BC::Proto::CBlockHeader &header = headers[i].Header;
      if (i && header.HashPrevBlock != prevHash) {
        // TODO: stop downloading process using this peer
        LOG_F(INFO, "%s: invalid header sequence received", currentPeer->Name.c_str());
        disconnectPeerFromBlockSource(currentPeer, blockSourcePtr);
        return;
      }

      // An index that already paid for this header is not asked to pay again: without this a
      // replayed headers message costs a peer nothing and this node a full batch of hashes
      const BC::Proto::BlockHashTy hash = header.GetHash();
      auto It = BlockIndex_->blockIndex().find(hash);
      workValid[i] = It != BlockIndex_->blockIndex().end() &&
                     It->second->hasFlags(BFWorkChecked);
      if (!workValid[i]) {
        headersToCheck.push_back(&header);
        checkPositions.push_back(i);
      }

      prevHash = hash;
    }

    if (!headersToCheck.empty()) {
      std::unique_ptr<bool[]> checked(new bool[headersToCheck.size()]);
      BC::Common::checkConsensusMulti(headersToCheck.data(), headersToCheck.size(), ccCtx,
                                      *ChainParams_, checked.get());
      for (size_t i = 0; i < headersToCheck.size(); i++)
        workValid[checkPositions[i]] = checked[i];
    }

    // Work is the only thing a header can fail on, and it is already known for all of them
    BC::Common::BlockIndex *index = nullptr;
    for (size_t i = 0; i < headers.size(); i++) {
      if (!workValid[i]) {
        LOG_F(INFO, "%s: invalid header with hash %s received", currentPeer->Name.c_str(), headers[i].Header.GetHash().getHexLE().c_str());
        disconnectPeerFromBlockSource(currentPeer, blockSourcePtr);
        return;
      }

      index = addHeader(*BlockIndex_, *ChainParams_, *Pipeline_, headers[i].Header, /*workChecked=*/true);
      indexes[i] = index;
    }

    currentPeer->noteHeight(index->knownHeight());
    // Use the received header: indexes.front()->Prev may still be under construction.
    auto *prev = BlockIndex_->indexByHash(headers.front().Header.HashPrevBlock);
    blockSource->enqueue(std::move(indexes), prev, token.consume(blockSource));
  } else {
    if (headers.empty())
      return;

    if (headers.front().Header.GetHash() == currentPeer->LastAskedBlock_->Header.GetHash()) {
      // Current peer still on same chain with linked block source
      currentPeer->LastKnownBlock_ = currentPeer->LastAskedBlock_;
    } else {
      // Current peer have more short chain than block source or on another chain
      bool currentPeerOnAnotherChain = true;
      auto I = BlockIndex_->blockIndex().find(headers.front().Header.GetHash());
      if (I != BlockIndex_->blockIndex().end()) {
        BC::Common::BlockIndex *index = currentPeer->LastAskedBlock_;
        BC::Common::BlockIndex *receivedIndex = I->second;
        while (index && index->knownHeight() > receivedIndex->knownHeight())
          index = index->Prev;

        if (index == receivedIndex) {
          // Peers are on same chains but 'currentPeer' have less block synced
          // Don't use 'currentPeer' for block downloading some time
          currentPeerOnAnotherChain = false;
        }
      }

      if (currentPeerOnAnotherChain) {
        bool newSourceCreated = false;
        auto nextBlockSource = blockSource->next(ThreadsNum_, true, newSourceCreated);
        connectPeerToBlockSource(currentPeer, blockSource, nextBlockSource.get(), newSourceCreated);
      } else {
        disconnectPeerFromBlockSource(currentPeer, blockSourcePtr);
        // TODO: start timer and try reuse this peer later
      }
    }
  }
}

void Node::Sync(Peer *peer,
                const BC::Proto::BlockHashTy &hash,
                void *data,
                size_t size,
                size_t memorySize,
                bool scheduledBlock,
                bool downloadFinished)
{
  // Network workers deserialize before publication. Scheduled downloads build sync mode segments;
  // live relay remains an immediate one-block segment.
  BC::Common::BlockIndex *attached = nullptr;
  size_t unpackedSize = 0;
  xmstream stream(data, size);
  auto *block = BTC::unpack2<BC::Proto::CBlock>(stream, &unpackedSize);
  EBlockDataResult result = EBlockDataResult::Invalid;
  if (block && stream.remaining() == 0) {
    intrusive_ptr<BC::Common::CIndexCacheObject> object(
      new BC::Common::CIndexCacheObject(&Storage_->cache(), data, size, memorySize,
                                       block, unpackedSize, !scheduledBlock));
    result = addBlock(*BlockIndex_, *ChainParams_, *Pipeline_, object,
                      std::numeric_limits<uint32_t>::max(),
                      std::numeric_limits<uint32_t>::max(), &attached);
  } else {
    operator delete(block);
    operator delete(data);
  }
  if (scheduledBlock && downloadFinished)
    Pipeline_->setMode(EBlockPipelineMode::Live);

  if (result == EBlockDataResult::Invalid) {
    // The header unserialized in onBlockData, the body did not: nothing of the block survived,
    // and the stalled-block collector asks somebody else for it
    LOG_F(ERROR, "%s: can't unserialize block %s, stop downloading blocks from this peer",
          peer->Name.c_str(), hash.getHexLE().c_str());
    intrusive_ptr<BlockSource> blockSourcePtr(peer->BlockSource_);
    if (blockSourcePtr.get())
      disconnectPeerFromBlockSource(peer, blockSourcePtr);
    // Same reason as in scheduleBlocksDownload: a peer left without a source keeps the loop flag
    // raised, and the next connect can't start downloading
    peer->cancelDownloadBlocks();
    return;
  }

  const uint32_t attachedHeight = result == EBlockDataResult::Accepted ?
                                  attached->knownHeight() : std::numeric_limits<uint32_t>::max();
  if (result == EBlockDataResult::Accepted) {
    peer->noteHeight(attachedHeight);

    // Anchor for the stalled-block collector: survives source restarts, so holes below anything
    // ever received stay requestable during cache overflow. Scheduled blocks only: a relayed tip
    // during catch-up sits far above the download window and would turn the walk into the whole chain
    if (scheduledBlock && attachedHeight != std::numeric_limits<uint32_t>::max()) {
      BC::Common::BlockIndex *frontier = ReceivedFrontier_.load(std::memory_order_acquire);
      while ((!frontier || attachedHeight > frontier->knownHeight()) &&
             !ReceivedFrontier_.compare_exchange_weak(frontier,
                                                       attached,
                                                       std::memory_order_release,
                                                       std::memory_order_acquire))
        ;
    }
  }

  if (downloadFinished) {
    if (result == EBlockDataResult::Accepted) {
      // Best chain lags the received block here: blocks are still in the pipeline
      auto best = BlockIndex_->best();
      LOG_F(INFO, "Best chain: %s(%u); Last received: %s(%u); cache: %.3lfM",
            best->Header.GetHash().getHexLE().c_str(), best->Height,
            hash.getHexLE().c_str(), attachedHeight,
            Storage_->cache().size() / 1048576.0f);
    }

    // The batch is over whatever the pipeline said about its last block: a duplicate delivered
    // by a faster peer first must not kill the download loop. A synced peer has no source
    if (peer->BlockSource_.get() && peer->startDownloadBlocks())
      scheduleBlocksDownload(peer);
  }

  if (result == EBlockDataResult::Accepted) {
    // Nothing of the block is known yet, its predecessor included: ask for the chain it hangs on
    if (!scheduledBlock && attachedHeight == std::numeric_limits<uint32_t>::max()) {
      LOG_F(INFO, "%s: orphan block %s received, node may not be synchronized", peer->Name.c_str(), hash.getHexLE().c_str());

      bool newSourceCreated = false;
      auto blockSource = BlockSources_.head(ThreadsNum_, true, newSourceCreated);
      bool connectedToNewBlockSource = connectPeerToBlockSource(peer, nullptr, blockSource.get(), newSourceCreated);

      if (newSourceCreated) {
        if (connectedToNewBlockSource) {
          // Current peer became a block source, try connect other peers to it
          enumeratePeers([this, &blockSource](Peer *connectedPeer) {
            connectPeerToBlockSource(connectedPeer, nullptr, blockSource.get(), false);
          });
        } else {
          BlockSources_.releaseBlockSource(blockSource.get());
        }
      }
    }
  }
}
void Node::Sync(std::vector<BC::Proto::BlockHashTy>&)
{
  // TODO: check that hashes belongs to current block source
}

bool Node::StartTcpServer(HostAddress address, const char *name, aioObject **socket, aioAcceptCb callback)
{
  char addressAsString[64];
  {
    struct in_addr a;
    a.s_addr = address.ipv4;
    snprintf(addressAsString, sizeof(addressAsString), "%s:%u", inet_ntoa(a), static_cast<unsigned>(address.port));
  }

  socketTy socketFd = socketCreate(AF_INET, SOCK_STREAM, IPPROTO_TCP, 1);
  socketReuseAddr(socketFd);
  if (socketBind(socketFd, &address) != 0) {
    LOG_F(ERROR, "Can't start %s server at address %s (bind error; address already used)", name, addressAsString);
    socketClose(socketFd);
    return false;
  }

  if (socketListen(socketFd) != 0) {
    LOG_F(ERROR, "Can't start %s server at address %s (listen error)", name, addressAsString);
    socketClose(socketFd);
    return false;
  }

  *socket = newSocketIo(Base, socketFd);
  aioAccept(*socket, 0, callback, this);
  LOG_F(INFO, "%s server started at %s", name, addressAsString);
  return true;
}

void Node::buildBlockLocator(xvector<BC::Proto::BlockHashTy> &hashes, BC::Common::BlockIndex *start)
{
  if (start->Height > 0) {
    uint32_t step = 1;
    hashes.emplace_back(start->Header.GetHash());
    for (uint32_t i = start->Height-1; i > step; i -= step) {
      if (BC::Common::BlockIndex *index = BlockIndex_->indexByHeight(i))
        hashes.emplace_back(index->Header.GetHash());
      else
        break;

      if (hashes.size() >= 8)
        step *=2;
    }
  }

  hashes.emplace_back(ChainParams_->GenesisBlock.Header.GetHash());
}

bool Node::connectPeerToBlockSource(Peer *peer, BlockSource *current, BlockSource *next, bool isProducer)
{
  if (peer->BlockSource_.compare_and_exchange(current, next)) {
    LOG_F(INFO, "Begin downloading %s from %s", isProducer ? "headers & blocks" : "blocks", peer->Name.c_str());
    peer->IsProducerPeer_ = isProducer;
    if (isProducer) {
      xvector<BC::Proto::BlockHashTy> blockLocator;
      buildBlockLocator(blockLocator, BlockIndex_->best());
      peer->downloadHeaders(std::move(blockLocator), BC::Proto::BlockHashTy::zero());
    }

    if (peer->startDownloadBlocks())
      scheduleBlocksDownload(peer);

    peer->ping();
    return true;
  }

  return false;
}

bool Node::switchBlockSource(Peer *peer, BlockSource *current)
{
  bool newSourceCreated = false;
  intrusive_ptr<BlockSource> next = current->next(ThreadsNum_, false, newSourceCreated);
  if (peer->BlockSource_.compare_and_exchange(current, next.get())) {
    if (peer->IsProducerPeer_)
      BlockSources_.releaseBlockSource(current);
    peer->IsProducerPeer_ = false;

    if (next.get() == nullptr)
      LOG_F(INFO, "stop downloading blocks from %s", peer->Name.c_str());

    return next.get();
  } else {
    return false;
  }
}

void Node::disconnectPeerFromBlockSource(Peer *peer, intrusive_ptr<BlockSource> &current)
{
  LOG_F(INFO, "stop downloading blocks from %s", peer->Name.c_str());
  peer->BlockSource_.reset();
  if (peer->IsProducerPeer_)
    BlockSources_.releaseBlockSource(current.get());
}

bool Node::scheduleBlocksDownload(Peer *slave)
{
  intrusive_ptr<BlockSource> blockSourcePtr(slave->BlockSource_);
  if (!blockSourcePtr.get()) {
    // Peer without a source is the normal state of a synced node, nothing to report. The loop flag
    // has to be dropped anyway, otherwise the next connect can't start downloading
    slave->cancelDownloadBlocks();
    return false;
  }

  BlockSource &blockSource = *blockSourcePtr.get();

  if (blockSource.downloadFinished()) {
    // All blocks downloaded, switch to other block source or stop downloading blocks
    if (switchBlockSource(slave, &blockSource))
      slave->scheduleBlocksDownload(100*1000);
    else if (!slave->BlockSource_.get())
      // Lost the switch to a concurrent one: that thread owns the loop now, don't reset it
      slave->cancelDownloadBlocks();

    return false;
  }

  // Calculate coefficient for adjusting batch size
  bool blockCacheOverflow = Storage_->cache().overflow();
  double coeff = (300.0+slave->averagePing()) / slave->averageDownloadTime();
  // Normalize coefficient
  coeff = std::max(coeff, 0.25);
  coeff = std::min(coeff, 4.0);
  if (blockCacheOverflow)
    coeff /= 16.0;
  // Calculate batch size
  size_t batchSize = static_cast<size_t>(slave->LastBatchSize_ * coeff);
  // Normalize batch size
  batchSize = std::max(batchSize, static_cast<size_t>(1));
  batchSize = std::min(batchSize, static_cast<size_t>(1024));

  std::vector<BC::Common::BlockIndex*> indexes;
  if (!blockSource.dequeue(indexes, batchSize, blockCacheOverflow)) {
    // Block source is empty at this moment
    if (blockSource.headersDownloadingFinished() || blockCacheOverflow) {
      // Collect stalled blocks
      blockSource.processStalledBlocks(ReceivedFrontier_.load(std::memory_order_acquire));
      if (!blockSource.dequeue(indexes, batchSize, blockCacheOverflow)) {
        slave->scheduleBlocksDownload(1*1000000);
        return false;
      }

      if (blockCacheOverflow)
        LOG_F(WARNING, "Block cache overflow, retry download stalled blocks");
    } else {
      // Block source downloads headers too slow, wait it
      slave->scheduleBlocksDownload(5*1000000);
      return false;
    }
  }

  LOG_F(WARNING, "%s: download time: %u, last batch size: %zu, new batch size: %zu; ping: %u", slave->Name.c_str(), slave->averageDownloadTime(), slave->LastBatchSize_, batchSize, slave->averagePing());

  auto *lastKnown = blockSource.lastKnownIndex();
  if (!slave->IsProducerPeer_ && lastKnown && lastKnown->hasFlags(BFHeaderReady)) {
    // lastKnownIndex is null until the first headers batch lands: the retry queue can feed a
    // fresh source before that, and the probe makes no sense without a master header anyway
    if (!slave->LastKnownBlock_ || indexes.back()->knownHeight() > slave->LastKnownBlock_->knownHeight()) {
      // Master peer contains last received header, we can build block locator based on this header
      // and use getheaders message for checking slave peer chain
      slave->LastAskedBlock_ = lastKnown;
      xvector<BC::Proto::BlockHashTy> hashes;
      buildBlockLocator(hashes, slave->LastAskedBlock_->Prev);
      slave->downloadHeaders(std::move(hashes), slave->LastAskedBlock_->Header.GetHash());
//      LOG_F(WARNING, "Update known index for peer %s %s (from block %s (%u))", slave->Name.c_str(), hashes.front().ToString().c_str(), slave->LastAskedBlock_->Prev->Header.GetHash().ToString().c_str(), slave->LastAskedBlock_->Prev->Height);
    }
  }

  auto now = std::chrono::steady_clock::now();
  std::vector<BC::Proto::BlockHashTy> hashes;
  for (const auto &index: indexes) {
    auto downloadTime = std::chrono::duration_cast<std::chrono::seconds>(now - index->DownloadingStartTime).count();
    uint32_t flags = index->Flags.load(std::memory_order_acquire);
    // HeaderDone makes the hash readable; DataWriteStarted only suppresses duplicate downloads.
    if ((flags & (BFHeaderDone | BFDataWriteStarted | BFInvalid)) == BFHeaderDone &&
        (index->DownloadingStartTime == TimeUnknown || downloadTime > 8)) {
      index->DownloadingStartTime = now;
      hashes.emplace_back(index->Header.GetHash());
    }
  }

  if (!hashes.empty())
    slave->downloadBlocks(hashes);
  else
    slave->scheduleBlocksDownload(1*1000000);

//  LOG_F(WARNING, "Requested %zu blocks from %s ([%s(%u), %s(%u)]", hashes.size(), slave->Name.c_str(), hashes.front().ToString().c_str(), indexes.front()->Height, hashes.back().ToString().c_str(), indexes.back()->Height);
  return true;
}

}
}
