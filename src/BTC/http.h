#pragma once

#include "common/chainStats.h"
#include "common/hostAddress.h"
#include "common/intrusive_ptr.h"
#include <asyncio/asyncio.h>
#include <p2putils/HttpRequestParse.h>
#include <optional>
#include <unordered_map>

#include "BC/bc.h"
#include "rapidjson/document.h"

class BlockDatabase;
class BlockInMemoryIndex;

namespace JSON {
class Object;
}

namespace BC {
namespace DB {
class Archive;
}

namespace Mempool {
struct CRecord;
}

namespace Network {

class Node;
class HttpApiNode;

class HttpApiConnection {
public:
  uintptr_t ref_fetch_add(uintptr_t tag) { return objectIncrementReference(aioObjectHandle(Socket_), tag); }
  uintptr_t ref_fetch_sub(uintptr_t tag) { return objectDecrementReference(aioObjectHandle(Socket_), tag); }

private:
  enum FunctionTy {
    fnUnknown = 0,
    fnAddressesInfo,
    fnAddressesTxs,
    fnAddressesUtxo,
    fnBlocksByHash,
    fnBlocksByHeight,
    fnBlocksLatest,
    fnBlocksList,
    fnBlocksRaw,
    fnBlocksTxs,
    fnMempoolSummary,
    fnMempoolTxs,
    fnSearch,
    fnStatsChain,
    fnStatsRichList,
    fnSystemHealth,
    fnSystemSummary,
    fnTxsByBlockHash,
    fnTxsByBlockHeight,
    fnTxsByTxid,
    fnTxsLatest,
    fnTxsRaw,
    fnTxsSend
  };

  static std::unordered_map<std::string, HttpApiConnection::FunctionTy> FunctionNameMap_;

  BlockInMemoryIndex &BlockIndex_;
  BC::Common::ChainParams &ChainParams_;
  BlockDatabase *BlockDb_ = nullptr;
  BC::Network::Node *Node_ = nullptr;
  BC::DB::Archive *Storage_ = nullptr;
  HttpApiNode *HttpNode_ = nullptr;
  aioObject *Socket_ = nullptr;
  HostAddress Address;
  HttpRequestParserState ParserState;
  char buffer[65536];
  size_t oldDataSize = 0;

  std::atomic<unsigned> Deleted_ = 0;

  // RPC context
  struct CContext {
    int Method = hmUnknown;
    FunctionTy Function = fnUnknown;
    std::string Path;
    std::string Request;
    // HTTP/1.1 keeps the connection unless the client asks to close it; HTTP/1.0 only on request
    bool KeepAlive = false;
    bool Complete = false;
  } Context;

  static void socketDestructorCb(aioObjectRoot*, void *arg);
  static void readCb(AsyncOpStatus status, aioObject*, size_t size, void *arg) { static_cast<HttpApiConnection*>(arg)->onRead(status, size); }
  static void writeCb(AsyncOpStatus, aioObject*, size_t, void *arg) { static_cast<HttpApiConnection*>(arg)->onWrite(); }
  static int parseCb(HttpRequestComponent *component, void *arg) { return static_cast<HttpApiConnection*>(arg)->onParse(component); }

public:
  HttpApiConnection(BlockInMemoryIndex &blockIndex,
                    BC::Common::ChainParams &chainParams,
                    BlockDatabase &blockDb,
                    BC::Network::Node &node,
                    BC::DB::Archive &storage,
                    HttpApiNode *httpNode,
                    HostAddress address,
                    aioObject *socket);
  void start();
  int onParse(HttpRequestComponent *component);
  void onRead(AsyncOpStatus status, size_t size);
  void handleRequest();
  void onWrite();

  // Functions
  void onAddressesInfo(rapidjson::Document &request);
  void onAddressesTxs(rapidjson::Document &request);
  void onAddressesUtxo(rapidjson::Document &request);
  void onBlocksByHash(rapidjson::Document &request);
  void onBlocksByHeight(rapidjson::Document &request);
  void onBlocksLatest(rapidjson::Document &request);
  void onBlocksList(rapidjson::Document &request);
  void onBlocksRaw(rapidjson::Document &request);
  void onBlocksTxs(rapidjson::Document &request);
  void onMempoolSummary(rapidjson::Document &request);
  void onMempoolTxs(rapidjson::Document &request);
  void onSearch(rapidjson::Document &request);
  void onStatsChain(rapidjson::Document &request);
  void onStatsRichList(rapidjson::Document &request);
  void onSystemHealth(rapidjson::Document &request);
  void onSystemSummary(rapidjson::Document &request);
  void onTxsByBlockHash(rapidjson::Document &request);
  void onTxsByBlockHeight(rapidjson::Document &request);
  void onTxsByTxid(rapidjson::Document &request);
  void onTxsLatest(rapidjson::Document &request);
  void onTxsRaw(rapidjson::Document &request);
  void onTxsSend(rapidjson::Document &request);

  // Helpers
  void reply404();
  void replyWithError(const std::string &code,
                      const std::string &message,
                      const std::string &field,
                      const std::string &reason);

  // The pinned BIP30 repeat this txid belongs to, nullptr for every other
  // transaction: the databases keyed by txid hold one of its two inclusions
  const BTC::Common::CBIP30Repeat *bip30Repeat(const BC::Proto::TxHashTy &txid) const;

  // What a block says of itself beyond its index entry
  struct CBlockSummary {
    uint64_t TxCount = 0;
    int64_t Reward = 0;
    // Known to the block statistics database alone
    std::optional<int64_t> Fees;
  };
  bool readBlockSummary(BC::Common::BlockIndex *index, CBlockSummary &summary);
  void serializeBlock(xmstream &stream, const BC::Common::BlockIndex *index, const CBlockSummary &summary);
  void serializeTx(xmstream &stream, const BC::Proto::TxHashTy &txid, const BC::Proto::CTransaction &tx, const BC::Proto::CTxLinkedOutputs &txOutputs, const BC::Common::BlockIndex *index, bool isCoinbase, uint64_t confirmations);
  // The short form of a transaction in the lists (block, mempool): no inputs and
  // outputs, so no address encoding and no spentdb. The full form is txs/by_txid
  void serializeTxSummary(JSON::Object &txObject, const BC::Proto::TxHashTy &txid, const BC::Proto::CTransaction &tx, const BC::Proto::CTxLinkedOutputs &txOutputs, const BC::Common::BlockIndex *index, bool isCoinbase, uint32_t sizeBytes);
  void serializeMempoolTx(xmstream &stream, const BC::Mempool::CRecord &record);
  void serializeMempoolTxSummary(JSON::Object &txObject, const BC::Mempool::CRecord &record);
  // A transaction from the mempool snapshot; false when it is not there
  bool replyMempoolTx(const BC::Proto::TxHashTy &txid);

  void reply200(xmstream &stream);
  size_t startChunk(xmstream &stream);
  void finishChunk(xmstream &stream, size_t offset);

  void replyNotImplemented() { replyWithError("NOT_IMPLEMENTED", "", "", ""); }

  friend class HttpApiNode;
};


class HttpApiNode {
private:
  BlockInMemoryIndex *BlockIndex_;
  BC::Common::ChainParams *ChainParams_;
  BlockDatabase *BlockDb_;
  BC::Network::Node *Node_;
  BC::DB::Archive *Storage_;
  HostAddress LocalAddress;
  aioObject *ServerSocket = nullptr;
  CChainStats ChainStats_;

private:
  static void acceptCb(AsyncOpStatus status, aioObject *object, HostAddress address, socketTy socketFd, void *arg);
  void onAccept(HostAddress address, aioObject *socket);

public:
  bool init(BlockInMemoryIndex *blockIndex, BC::Common::ChainParams *chainParams, BlockDatabase *blockDb, BC::Network::Node *node, BC::DB::Archive &storage, asyncBase *mainBase, HostAddress localAddress);
  void removeConnection(HttpApiConnection *connection);
  CChainStats &chainStats() { return ChainStats_; }
};

}
}
