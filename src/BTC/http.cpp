// Copyright (c) 2020 Ivan K.
// Copyright (c) 2020 The BCNode developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include "http.h"
#include "blockIndex.h"
#include "common/blockDataBase.h"
#include "common/jsonSerializer.h"
#include "common/rapidJsonHelper.h"
#include "common/smallStream.h"
#include "common/utils.h"
#include "db/archive.h"
#include "BC/network.h"
#include <asyncio/socket.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <optional>
#include <stdio.h>
#include <type_traits>
#include <vector>
#include "../loguru.hpp"

// A float for statistics: six significant digits, more than a chart or a tile shows. JSON has
// no inf or nan, those go as null
static inline void formatNumber(char (&buffer)[32], double value)
{
  if (std::isfinite(value))
    snprintf(buffer, sizeof(buffer), "%.6g", value);
  else
    snprintf(buffer, sizeof(buffer), "null");
}

static inline void addNumber(JSON::Object &object, const char *name, double value)
{
  char buffer[32];
  formatNumber(buffer, value);
  object.addCustom(name, buffer);
}

static inline void addNumber(JSON::Array &array, double value)
{
  char buffer[32];
  formatNumber(buffer, value);
  array.addCustom(buffer);
}

// The block nonce is a 32 bit integer in most coins, but a 256 bit blob in ZEC
template<typename T>
static inline void addNonce(JSON::Object &object, const T &nonce)
{
  if constexpr (std::is_integral_v<T>)
    object.addInt("nonce", nonce);
  else
    object.addString("nonce", nonce.getHexLE());
}

namespace BC {
namespace Network {

std::unordered_map<std::string, HttpApiConnection::FunctionTy> HttpApiConnection::FunctionNameMap_ = {
  {"api/v1/addresses/info", fnAddressesInfo},
  {"api/v1/addresses/txs", fnAddressesTxs},
  {"api/v1/addresses/utxo", fnAddressesUtxo},
  {"api/v1/blocks/by_hash", fnBlocksByHash},
  {"api/v1/blocks/by_height", fnBlocksByHeight},
  {"api/v1/blocks/latest", fnBlocksLatest},
  {"api/v1/blocks/list", fnBlocksList},
  {"api/v1/blocks/raw", fnBlocksRaw},
  {"api/v1/blocks/txs", fnBlocksTxs},
  {"api/v1/mempool/summary", fnMempoolSummary},
  {"api/v1/mempool/txs", fnMempoolTxs},
  {"api/v1/search", fnSearch},
  {"api/v1/stats/chain", fnStatsChain},
  {"api/v1/stats/rich_list", fnStatsRichList},
  {"api/v1/system/health", fnSystemHealth},
  {"api/v1/system/summary", fnSystemSummary},
  {"api/v1/txs/by_block_hash", fnTxsByBlockHash},
  {"api/v1/txs/by_block_height", fnTxsByBlockHeight},
  {"api/v1/txs/by_txid", fnTxsByTxid},
  {"api/v1/txs/latest", fnTxsLatest},
  {"api/v1/txs/raw", fnTxsRaw},
  {"api/v1/txs/send", fnTxsSend}
};

// HttpApiConnection

void BC::Network::HttpApiConnection::socketDestructorCb(aioObjectRoot*, void *arg)
{
  delete static_cast<BC::Network::HttpApiConnection*>(arg);
}

BC::Network::HttpApiConnection::HttpApiConnection(BlockInMemoryIndex &blockIndex, BC::Common::ChainParams &chainParams, BlockDatabase &blockDb, BC::Network::Node &node, BC::DB::Archive &storage, HttpApiNode *httpNode, HostAddress address, aioObject *socket) :
  BlockIndex_(blockIndex), ChainParams_(chainParams), BlockDb_(&blockDb), Node_(&node), Storage_(&storage), HttpNode_(httpNode), Socket_(socket), Address(address)
{
  httpRequestParserInit(&ParserState);
  objectSetDestructorCb(aioObjectHandle(Socket_), socketDestructorCb, this);
}

void BC::Network::HttpApiConnection::start()
{
  aioRead(Socket_, buffer, sizeof(buffer), afNone, 0, readCb, this);
}

int BC::Network::HttpApiConnection::onParse(HttpRequestComponent *component)
{
  switch (component->type) {
    case httpRequestDtMethod : {
      Context.Method = component->method;
      break;
    }
    case httpRequestDtUriPathElement : {
      if (!Context.Path.empty())
        Context.Path.push_back('/');
      Context.Path.append(component->data.data, component->data.data + component->data.size);
      break;
    }
    case httpRequestDtData : {
      Context.Request.append(component->data.data, component->data.data + component->data.size);
      break;
    }
    case httpRequestDtDataLast : {
      // Response here
      // Append last request data
      Context.Request.append(component->data.data, component->data.data + component->data.size);

      // Search function
      // All functions uses POST method
      auto It = FunctionNameMap_.find(Context.Path);
      if (It == FunctionNameMap_.end() || Context.Method != hmPost) {
        reply404();
        return 0;
      }
      Context.Function = It->second;

      // Parse request (must be object)
      rapidjson::Document document;
      document.Parse(!Context.Request.empty() ? Context.Request.c_str() : "{}");
      if (document.HasParseError() || !document.IsObject()) {
        replyWithError("INVALID_JSON", "", "", "");
        return 1;
      }

      switch (Context.Function) {
        case fnAddressesInfo: onAddressesInfo(document); break;
        case fnAddressesTxs : onAddressesTxs(document); break;
        case fnAddressesUtxo : onAddressesUtxo(document); break;
        case fnBlocksByHash : onBlocksByHash(document); break;
        case fnBlocksByHeight : onBlocksByHeight(document); break;
        case fnBlocksLatest : onBlocksLatest(document); break;
        case fnBlocksList : onBlocksList(document); break;
        case fnBlocksRaw : onBlocksRaw(document); break;
        case fnBlocksTxs : onBlocksTxs(document); break;
        case fnMempoolSummary : onMempoolSummary(document); break;
        case fnMempoolTxs : onMempoolTxs(document); break;
        case fnSearch : onSearch(document); break;
        case fnStatsChain : onStatsChain(document); break;
        case fnStatsRichList : onStatsRichList(document); break;
        case fnSystemHealth : onSystemHealth(document); break;
        case fnSystemSummary : onSystemSummary(document); break;
        case fnTxsByBlockHash : onTxsByBlockHash(document); break;
        case fnTxsByBlockHeight : onTxsByBlockHeight(document); break;
        case fnTxsByTxid : onTxsByTxid(document); break;
        case fnTxsLatest : onTxsLatest(document); break;
        case fnTxsRaw : onTxsRaw(document); break;
        case fnTxsSend : onTxsSend(document); break;
        default: reply404(); return 1;
      }

      break;
    }
    default :
      break;
  }

  return 1;
}

void BC::Network::HttpApiConnection::onAddressesInfo(rapidjson::Document &request)
{
  bool isValid = true;
  std::string errorField;
  std::string address;
  jsonParseString(request, "address", address, &isValid, errorField);
  if (!isValid) {
    replyWithError("REQUEST_FORMAT_ERROR", "", errorField, "");
    return;
  }

  BC::Script::CAddress addressHash;
  if (!BC::Script::addressFromString(address, ChainParams_.PublicKeyPrefix, ChainParams_.ScriptPrefix, ChainParams_.Bech32Prefix, addressHash)) {
    replyWithError("REQUEST_FORMAT_ERROR", "", "address", address);
    return;
  }

  if (!Storage_->AddrDb_) {
    replyWithError("DATABASE_NOT_ENABLED", "", "", "");
    return;
  }

  // Unknown address is not an error: all counters are zero
  DB::CAddrValue info;
  Storage_->AddrDb_->queryAddr(addressHash, info);

  xmstream stream;
  reply200(stream);
  size_t offset = startChunk(stream);

  {
    JSON::Object reply(stream);
    reply.addField("address");
    {
      JSON::Object object(stream);
      object.addString("address", address);
      object.addString("balance", FormatMoney(info.Received - info.Sent, BC::Configuration::RationalPartSize));
      object.addString("total_received", FormatMoney(info.Received, BC::Configuration::RationalPartSize));
      object.addString("total_sent", FormatMoney(info.Sent, BC::Configuration::RationalPartSize));
      object.addString("total_mined", FormatMoney(info.Mined, BC::Configuration::RationalPartSize));
      object.addInt("tx_count", info.TxCount);
      object.addInt("txin_count", info.TxInCount);
      object.addInt("txout_count", info.TxOutCount);
      object.addInt("utxo_count", info.TxOutCount - info.TxInCount);
      object.addInt("mined_tx_count", info.MinedTxCount);
    }
  }

  finishChunk(stream, offset);
  aioWrite(Socket_, stream.data(), stream.sizeOf(), afWaitAll, 0, writeCb, this);
}

void BC::Network::HttpApiConnection::onAddressesTxs(rapidjson::Document &request)
{
  bool isValid = true;
  std::string errorField;
  std::string address;
  struct {
    uint64_t offset;
    uint64_t limit;
    std::string sort;
  } pagination;

  jsonParseString(request, "address", address, &isValid, errorField);
  jsonParseUInt64(request, "offset", &pagination.offset, 0, &isValid, errorField);
  jsonParseUInt64(request, "limit", &pagination.limit, 50, &isValid, errorField);
  jsonParseString(request, "sort", pagination.sort, "desc", &isValid, errorField);
  if (!isValid) {
    replyWithError("REQUEST_FORMAT_ERROR", "", errorField, "");
    return;
  }

  if (pagination.sort != "asc" && pagination.sort != "desc") {
    replyWithError("REQUEST_FORMAT_ERROR", "", "sort", "must be asc or desc");
    return;
  }
  if (pagination.limit > 500)
    pagination.limit = 500;

  BC::Script::CAddress addressHash;
  if (!BC::Script::addressFromString(address, ChainParams_.PublicKeyPrefix, ChainParams_.ScriptPrefix, ChainParams_.Bech32Prefix, addressHash)) {
    replyWithError("REQUEST_FORMAT_ERROR", "", "address", address);
    return;
  }

  // The transaction database is not on this path: a history element carries the
  // position of its transaction and the block file is read directly
  if (!Storage_->AddrHistoryDb_) {
    replyWithError("DATABASE_NOT_ENABLED", "", "", "");
    return;
  }

  // The address tx count arrives with any range read; a probe read of the first
  // element gets it before the page position can be computed
  uint64_t total = 0;
  {
    DB::CQueryAddrHistory probe;
    if (Storage_->AddrHistoryDb_->queryAddrHistory(addressHash, 0, 1, probe))
      total = probe.TotalTxCount;
  }

  bool isAscending = pagination.sort == "asc";
  uint64_t from = 0;
  uint64_t count = 0;
  if (pagination.offset < total) {
    if (isAscending) {
      from = pagination.offset;
      count = total - pagination.offset;
    } else {
      uint64_t end = total - pagination.offset;
      from = end > pagination.limit ? end - pagination.limit : 0;
      count = end - from;
    }
    if (count > pagination.limit)
      count = pagination.limit;
  }

  DB::CQueryAddrHistory history;
  if (count)
    Storage_->AddrHistoryDb_->queryAddrHistory(addressHash, from, count, history);

  const BC::Common::BlockIndex *best = BlockIndex_.best();

  xmstream stream;
  reply200(stream);
  size_t offset = startChunk(stream);

  {
    JSON::Object reply(stream);
    reply.addString("address", address);
    reply.addField("items");
    {
      JSON::Array itemsArray(stream);
      for (size_t i = 0; i < history.Items.size(); i++) {
        // Descending order shows the newest transaction first
        const auto &item = history.Items[isAscending ? i : history.Items.size() - 1 - i];

        // The element itself says which block paid the address, so a BIP30 repeat
        // needs no special case: both of its inclusions are elements of this history
        BC::Common::BlockIndex *index = BlockIndex_.indexByHeight(item.Height);
        if (!index) {
          replyWithError("BLOCK_NOT_FOUND", "", "", std::to_string(item.Height));
          return;
        }

        DB::CQueryTransactionResult queryResult;
        if (!DB::readTransactionAt(index, item.TxIndex, item.TxSpan, *BlockDb_, queryResult)) {
          replyWithError("DATABASE_CORRUPTED", "", "", index->Header.GetHash().getHexLE());
          return;
        }

        itemsArray.addField();
        serializeTx(stream, queryResult.Tx, queryResult.LinkedOutputs, index, queryResult.TxNum == 0, best->Height - index->Height + 1, &item.Aggregate);
      }
    }

    reply.addField("pagination");
    {
      JSON::Object paginationObject(stream);
      paginationObject.addInt("total", total);
      paginationObject.addInt("limit", pagination.limit);
      paginationObject.addInt("offset", pagination.offset);
    }
  }

  finishChunk(stream, offset);
  aioWrite(Socket_, stream.data(), stream.sizeOf(), afWaitAll, 0, writeCb, this);
}

void BC::Network::HttpApiConnection::onAddressesUtxo(rapidjson::Document&)
{
  replyNotImplemented();
}

void BC::Network::HttpApiConnection::onBlocksByHash(rapidjson::Document &request)
{
  bool isValid = true;
  std::string errorField;
  BC::Proto::BlockHashTy hash;
  jsonParseBaseBlob(request, "block_hash", hash, &isValid, errorField);
  if (!isValid) {
    replyWithError("REQUEST_FORMAT_ERROR", "", errorField, "");
    return;
  }

  // Search block in index
  BC::Common::BlockIndex *index = BlockIndex_.indexByHash(hash);
  if (!index || !index->ready()) {
    replyWithError("BLOCK_NOT_FOUND", "", "" ,"");
    return;
  }

  auto object = objectByIndex(index, ChainParams_, *BlockDb_);
  if (!object.get()) {
    replyWithError("DATABASE_CORRUPTED", "", "" ,"");
    return;
  }

  // Serialize block
  xmstream stream;
  reply200(stream);
  size_t offset = startChunk(stream);
  {
    JSON::Object reply(stream);
    reply.addField("block");
    serializeBlock(stream, index, object.get(), hash);
  }
  finishChunk(stream, offset);
  aioWrite(Socket_, stream.data(), stream.sizeOf(), afWaitAll, 0, writeCb, this);
}

void BC::Network::HttpApiConnection::onBlocksByHeight(rapidjson::Document &request)
{
  bool isValid = true;
  std::string errorField;
  uint64_t height;
  jsonParseUInt64(request, "block_height", &height, &isValid, errorField);
  if (!isValid) {
    replyWithError("REQUEST_FORMAT_ERROR", "", errorField, "");
    return;
  }

  // Search block in index
  BC::Common::BlockIndex *index = BlockIndex_.indexByHeight(height);
  if (!index) {
    replyWithError("BLOCK_NOT_FOUND", "", "" ,"");
    return;
  }

  auto object = objectByIndex(index, ChainParams_, *BlockDb_);
  if (!object.get()) {
    replyWithError("DATABASE_CORRUPTED", "", "" ,"");
    return;
  }

  // Serialize block
  xmstream stream;
  reply200(stream);
  size_t offset = startChunk(stream);
  {
    JSON::Object reply(stream);
    reply.addField("block");
    serializeBlock(stream, index, object.get(), index->Header.GetHash());
  }
  finishChunk(stream, offset);
  aioWrite(Socket_, stream.data(), stream.sizeOf(), afWaitAll, 0, writeCb, this);
}

void BC::Network::HttpApiConnection::onBlocksLatest(rapidjson::Document&)
{
  BC::Common::BlockIndex *index = BlockIndex_.best();
  if (!index) {
    replyWithError("BLOCK_NOT_FOUND", "", "" ,"");
    return;
  }

  auto object = objectByIndex(index, ChainParams_, *BlockDb_);
  if (!object.get()) {
    replyWithError("DATABASE_CORRUPTED", "", "" ,"");
    return;
  }

  // Serialize block
  xmstream stream;
  reply200(stream);
  size_t offset = startChunk(stream);
  {
    JSON::Object reply(stream);
    reply.addField("block");
    serializeBlock(stream, index, object.get(), index->Header.GetHash());
  }
  finishChunk(stream, offset);
  aioWrite(Socket_, stream.data(), stream.sizeOf(), afWaitAll, 0, writeCb, this);
}

void BC::Network::HttpApiConnection::onBlocksList(rapidjson::Document &request)
{
  bool isValid = true;
  std::string errorField;
  struct {
    uint64_t offset;
    uint64_t limit;
    std::string sort;
  } pagination;

  jsonParseUInt64(request, "offset", &pagination.offset, 0, &isValid, errorField);
  jsonParseUInt64(request, "limit", &pagination.limit, 20, &isValid, errorField);
  jsonParseString(request, "sort", pagination.sort, "desc", &isValid, errorField);
  if (!isValid) {
    replyWithError("REQUEST_FORMAT_ERROR", "", errorField, "");
    return;
  }

  if (pagination.sort != "asc" && pagination.sort != "desc") {
    replyWithError("REQUEST_FORMAT_ERROR", "", "sort", "must be asc or desc");
    return;
  }

  bool isAscending = pagination.sort == "asc";

  BC::Common::BlockIndex *best = BlockIndex_.best();
  BC::Common::BlockIndex *current;
  if (isAscending) {
    current = BlockIndex_.indexByHeight(pagination.offset);
  } else {
    if (pagination.offset == 0)
      current = best;
    else
      current = BlockIndex_.indexByHeight(best->Height - pagination.offset);
  }

  if (!current) {
    replyWithError("BLOCK_NOT_FOUND", "", "" ,"");
    return;
  }

  xmstream stream;
  reply200(stream);
  size_t offset = startChunk(stream);

  {
    JSON::Object reply(stream);
    reply.addField("items");

    {
      JSON::Array itemsArray(stream);
      uint64_t i = 0;
      while (current && i < pagination.limit) {
        auto object = objectByIndex(current, ChainParams_, *BlockDb_);
        if (!object.get()) {
          replyWithError("DATABASE_CORRUPTED", "", "" ,"");
          return;
        }

        itemsArray.addField();
        serializeBlock(stream, current, object.get(), current->Header.GetHash());

        i++;
        current = isAscending ? current->Next : current->Prev;
      }
    }

    reply.addField("pagination");
    {
      JSON::Object paginationObject(stream);
      paginationObject.addInt("total", best->Height + 1);
      paginationObject.addInt("limit", pagination.limit);
      paginationObject.addInt("offset", pagination.offset);
    }
  }

  finishChunk(stream, offset);
  aioWrite(Socket_, stream.data(), stream.sizeOf(), afWaitAll, 0, writeCb, this);
}

void BC::Network::HttpApiConnection::onBlocksRaw(rapidjson::Document&)
{
  replyNotImplemented();
}

void BC::Network::HttpApiConnection::onBlocksTxs(rapidjson::Document &request)
{
  bool isValid = true;
  std::string errorField;
  std::optional<BC::Proto::BlockHashTy> hash;
  std::optional<uint64_t> height;
  struct {
    uint64_t offset;
    uint64_t limit;
  } pagination;

  jsonParseBaseBlob(request, "block_hash", hash, &isValid, errorField);
  jsonParseUInt64(request, "block_height", height, &isValid, errorField);
  jsonParseUInt64(request, "offset", &pagination.offset, 0, &isValid, errorField);
  jsonParseUInt64(request, "limit", &pagination.limit, 50, &isValid, errorField);
  if (!isValid) {
    replyWithError("REQUEST_FORMAT_ERROR", "", errorField, "");
    return;
  }

  BC::Common::BlockIndex *index = nullptr;
  if (height.has_value()) {
    index = BlockIndex_.indexByHeight(height.value());
  } else if (hash.has_value()) {
    index = BlockIndex_.indexByHash(hash.value());
  } else {
    replyWithError("REQUEST_FORMAT_ERROR", "", "", "both block_hash and block_height missing");
    return;
  }

  if (!index) {
    replyWithError("BLOCK_NOT_FOUND", "", "" ,"");
    return;
  }

  auto object = objectByIndex(index, ChainParams_, *BlockDb_);
  if (!object.get()) {
    replyWithError("DATABASE_CORRUPTED", "", "" ,"");
    return;
  }

  const BC::Common::BlockIndex *best = BlockIndex_.best();
  const BC::Proto::CBlock &block = *object.get()->block();
  const BC::Proto::CBlockLinkedOutputs &blockOutputs = object.get()->linkedOutputs();

  xmstream stream;
  reply200(stream);
  size_t offset = startChunk(stream);

  {
    JSON::Object reply(stream);
    reply.addField("block");
    {
      JSON::Object blockObject(stream);
      blockObject.addString("hash", index->Header.GetHash().getHexLE());
      blockObject.addInt("height", index->Height);
      blockObject.addInt("timestamp", index->Header.Time);
      blockObject.addInt("tx_count", block.Vtx.size());
    }
    reply.addField("items");

    {
      JSON::Array itemsArray(stream);

      for (size_t i = pagination.offset; i < block.Vtx.size() && i - pagination.offset < pagination.limit; i++) {
        const BC::Proto::CTransaction &tx = block.Vtx[i];
        const BC::Proto::CTxLinkedOutputs &txOutputs = blockOutputs.Tx[i];
        itemsArray.addField();
        serializeTx(stream, tx, txOutputs, index, i == 0, best->Height - index->Height + 1);
      }
    }

    reply.addField("pagination");
    {
      JSON::Object paginationObject(stream);
      paginationObject.addInt("total", block.Vtx.size());
      paginationObject.addInt("limit", pagination.limit);
      paginationObject.addInt("offset", pagination.offset);
    }
  }

  finishChunk(stream, offset);
  aioWrite(Socket_, stream.data(), stream.sizeOf(), afWaitAll, 0, writeCb, this);
}

void BC::Network::HttpApiConnection::onMempoolSummary(rapidjson::Document&)
{
  BC::Mempool::CMempool &mempool = Node_->mempool();
  BC::Mempool::CViewRef view = mempool.view();

  xmstream stream;
  reply200(stream);
  size_t offset = startChunk(stream);

  {
    JSON::Object object(stream);
    object.addBoolean("enabled", mempool.started());
    object.addBoolean("active", view.get() != nullptr);
    if (view.get()) {
      // Everything below is one publication: the base and the totals belong together
      object.addString("base_hash", view.get()->BaseHash.getHexLE());
      object.addInt("base_height", view.get()->BaseHeight);
      object.addInt("tx_count", view.get()->TxCount);
      object.addInt("size_bytes", view.get()->Bytes);
      object.addString("fees", FormatMoney(view.get()->Fees, BC::Configuration::RationalPartSize));
      // With an input no script check went through: a coin without them
      object.addInt("unverified", view.get()->Unverified);
      object.addInt("published", view.get()->PublishedTime);
    }

    auto value = [](const std::atomic<uint64_t> &counter) { return counter.load(std::memory_order_relaxed); };
    const BC::Mempool::CMempool::CStats &stats = mempool.stats();
    object.addField("writer");
    {
      JSON::Object writer(stream);
      writer.addInt("wakeups", value(stats.Wakeups));
      writer.addInt("messages", value(stats.Messages));
      writer.addInt("jumps", value(stats.Jumps));
      writer.addInt("resets", value(stats.Resets));
      writer.addInt("accepted", value(stats.Accepted));
      writer.addInt("rejected", value(stats.Rejected));
      writer.addInt("missing_inputs", value(stats.MissingInputs));
      writer.addInt("waiting", value(stats.Waiting));
      writer.addInt("confirmed", value(stats.Confirmed));
      writer.addInt("conflicted", value(stats.Conflicted));
      writer.addInt("expired", value(stats.Expired));
      writer.addInt("scripts_prechecked", value(stats.ScriptsPrechecked));
      writer.addInt("scripts_on_writer", value(stats.ScriptsOnWriter));
      writer.addInt("scripts_refused", value(stats.ScriptsRefused));
    }

    const BC::Network::CTxRelay::CStats &relayStats = Node_->txRelay().stats();
    object.addField("relay");
    {
      JSON::Object relay(stream);
      relay.addInt("messages", value(relayStats.Messages));
      relay.addInt("requested", value(relayStats.Requested));
      relay.addInt("duplicates", value(relayStats.Duplicates));
      relay.addInt("orphans", value(relayStats.Orphans));
      relay.addInt("dropped", value(relayStats.Dropped));
      relay.addInt("refused", value(relayStats.Refused));
      relay.addInt("punished", value(relayStats.Punished));
      relay.addInt("announced", value(relayStats.Announced));
      relay.addInt("served", value(relayStats.Served));
      relay.addInt("notfound", value(relayStats.NotFound));
      relay.addInt("rejected_by_peers", value(relayStats.RejectedByPeers));
    }
  }

  finishChunk(stream, offset);
  aioWrite(Socket_, stream.data(), stream.sizeOf(), afWaitAll, 0, writeCb, this);
}

// Newest first. The cursor is the insertion number of the last transaction of the previous page:
// a page from a later snapshot neither repeats nor skips what both snapshots hold
void BC::Network::HttpApiConnection::onMempoolTxs(rapidjson::Document &request)
{
  bool isValid = true;
  std::string errorField;
  std::optional<uint64_t> cursor;
  uint64_t limit = 20;
  jsonParseUInt64(request, "cursor", cursor, &isValid, errorField);
  jsonParseUInt64(request, "limit", &limit, 20, &isValid, errorField);
  if (!isValid || limit == 0 || limit > 100) {
    replyWithError("REQUEST_FORMAT_ERROR", "", !isValid ? errorField : "limit", "");
    return;
  }

  BC::Mempool::CViewRef view = Node_->mempool().view();
  if (!view.get()) {
    replyWithError("MEMPOOL_NOT_ACTIVE", "", "", "");
    return;
  }

  const BC::Mempool::CView &snapshot = *view.get();
  size_t index = cursor ? snapshot.upperBound(*cursor - std::min<uint64_t>(*cursor, 1)) : snapshot.RecordEnd;

  xmstream stream;
  reply200(stream);
  size_t offset = startChunk(stream);

  {
    JSON::Object object(stream);
    object.addString("base_hash", snapshot.BaseHash.getHexLE());
    object.addInt("base_height", snapshot.BaseHeight);
    object.addInt("tx_count", snapshot.TxCount);
    uint64_t last = 0;
    object.addField("txs");
    {
      JSON::Array txs(stream);
      uint64_t count = 0;
      while (index > 0 && count < limit) {
        const BC::Mempool::CRecord &record = snapshot.Generation->record(--index);
        if (!snapshot.visible(record))
          continue;
        txs.addField();
        serializeMempoolTx(stream, record);
        last = record.Body->Sequence;
        count++;
      }
    }
    // More may follow only below the last one shown
    if (last && index > 0)
      object.addInt("next_cursor", last);
    else
      object.addNull("next_cursor");
  }

  finishChunk(stream, offset);
  aioWrite(Socket_, stream.data(), stream.sizeOf(), afWaitAll, 0, writeCb, this);
}

void BC::Network::HttpApiConnection::onSearch(rapidjson::Document&)
{
  replyNotImplemented();
}

void BC::Network::HttpApiConnection::onStatsRichList(rapidjson::Document &request)
{
  bool isValid = true;
  std::string errorField;
  std::string sortBy;
  struct {
    uint64_t offset;
    uint64_t limit;
  } pagination;

  jsonParseUInt64(request, "offset", &pagination.offset, 0, &isValid, errorField);
  jsonParseUInt64(request, "limit", &pagination.limit, 100, &isValid, errorField);
  jsonParseString(request, "sort_by", sortBy, "balance", &isValid, errorField);
  if (!isValid) {
    replyWithError("REQUEST_FORMAT_ERROR", "", errorField, "");
    return;
  }

  if (pagination.limit > 500)
    pagination.limit = 500;
  if (pagination.offset + pagination.limit > 1000) {
    replyWithError("REQUEST_FORMAT_ERROR", "", "offset", "rich list depth is limited to 1000");
    return;
  }

  if (!Storage_->AddrDb_) {
    replyWithError("DATABASE_NOT_ENABLED", "", "", "");
    return;
  }

  std::vector<std::pair<BC::Script::CAddress, DB::CAddrValue>> top;
  if (!Storage_->AddrDb_->queryTop(sortBy, pagination.offset, pagination.limit, top)) {
    replyWithError("INDEX_NOT_ENABLED", "", "sort_by", sortBy);
    return;
  }

  xmstream stream;
  reply200(stream);
  size_t offset = startChunk(stream);

  {
    JSON::Object reply(stream);
    reply.addField("items");
    {
      JSON::Array itemsArray(stream);
      for (size_t i = 0; i < top.size(); i++) {
        DB::CAddrValue &value = top[i].second;

        std::string address58 = BC::Script::addressToString(top[i].first, ChainParams_.PublicKeyPrefix, ChainParams_.ScriptPrefix, ChainParams_.Bech32Prefix);
        if (address58.empty())
          address58 = bin2hexLowerCase(top[i].first.Data, top[i].first.payloadSize());

        itemsArray.addField();
        {
          JSON::Object itemObject(stream);
          itemObject.addInt("rank", pagination.offset + i + 1);
          itemObject.addString("address", address58);
          itemObject.addString("balance", FormatMoney(value.Received - value.Sent, BC::Configuration::RationalPartSize));
          itemObject.addString("total_received", FormatMoney(value.Received, BC::Configuration::RationalPartSize));
          itemObject.addString("total_sent", FormatMoney(value.Sent, BC::Configuration::RationalPartSize));
          itemObject.addInt("tx_count", value.TxCount);
          itemObject.addNull("percentage_of_supply");
        }
      }
    }

    reply.addField("pagination");
    {
      JSON::Object paginationObject(stream);
      paginationObject.addNull("total");
      paginationObject.addInt("limit", pagination.limit);
      paginationObject.addInt("offset", pagination.offset);
    }
  }

  finishChunk(stream, offset);
  aioWrite(Socket_, stream.data(), stream.sizeOf(), afWaitAll, 0, writeCb, this);
}

void BC::Network::HttpApiConnection::onStatsChain(rapidjson::Document &request)
{
  // A chart is a few hundred points: the limit keeps a reply in tens of kilobytes
  static constexpr uint64_t MaxPoints = 5000;
  constexpr uint64_t hourSeconds = CChainStats::HourSeconds;

  bool isValid = true;
  std::string errorField;
  uint64_t step = 0;
  std::optional<uint64_t> spanArg;
  std::optional<uint64_t> fromArg;
  std::optional<uint64_t> toArg;
  jsonParseUInt64(request, "step", &step, 86400, &isValid, errorField);
  jsonParseUInt64(request, "span", spanArg, &isValid, errorField);
  jsonParseUInt64(request, "from", fromArg, &isValid, errorField);
  jsonParseUInt64(request, "to", toArg, &isValid, errorField);
  if (isValid && (step < hourSeconds || step % hourSeconds != 0)) {
    replyWithError("REQUEST_FORMAT_ERROR", "", "step", "a multiple of " + std::to_string(hourSeconds) + " expected");
    return;
  }
  if (!isValid) {
    replyWithError("REQUEST_FORMAT_ERROR", "", errorField, "");
    return;
  }

  CChainStats::CSnapshotRef stats = HttpNode_->chainStats().current(BlockIndex_, ChainParams_);
  if (!stats.get()) {
    replyWithError("NOT_READY", "", "", "");
    return;
  }
  const CChainStats::CSnapshot &table = *stats.get();

  // Points of `step` seconds aligned to it. The range ends at the best block unless `to` says
  // otherwise, and starts `span` seconds before its end, or at `from`, or at the genesis block
  const uint64_t now = time(nullptr);
  const uint64_t tipTime = table.tip() ? table.tip()->Header.Time : 0;
  const uint64_t to = toArg ? *toArg : tipTime + 1;
  uint64_t from = table.firstHour() * hourSeconds;
  if (spanArg)
    from = to > *spanArg ? to - *spanArg : 0;
  else if (fromArg)
    from = *fromArg;
  from = from / step * step;
  const uint64_t count = to > from ? (to - from + step - 1) / step : 0;
  if (count > MaxPoints) {
    replyWithError("REQUEST_FORMAT_ERROR", "", "step", "more than " + std::to_string(MaxPoints) + " points");
    return;
  }

  // Hours of the table from the unix hour; the ones out of it have no blocks
  const uint64_t hours = table.hours();
  const uint64_t hoursPerPoint = step / hourSeconds;
  const int64_t firstIndex = static_cast<int64_t>(from / hourSeconds) - static_cast<int64_t>(table.firstHour());
  // The size before the range, summed over the shorter side of it: a recent range of a long
  // chain reads only its own hours
  const int64_t split = std::clamp<int64_t>(firstIndex, 0, static_cast<int64_t>(hours));
  uint64_t bytesBefore = 0;
  if (split <= static_cast<int64_t>(hours) - split) {
    for (int64_t i = 0; i < split; i++)
      bytesBefore += table.hour(i).Bytes;
  } else {
    bytesBefore = table.chainBytes();
    for (int64_t i = split; i < static_cast<int64_t>(hours); i++)
      bytesBefore -= table.hour(i).Bytes;
  }
  uint32_t firstHeight = 0;
  if (firstIndex >= static_cast<int64_t>(hours))
    firstHeight = table.tip() ? table.tip()->Height + 1 : 0;
  else if (firstIndex > 0)
    firstHeight = table.hour(firstIndex).FirstHeight;

  struct CPoint {
    uint32_t Blocks = 0;
    uint64_t Bytes = 0;
    double Work = 0;
    double Difficulty = 0;
  };
  std::vector<CPoint> points(count);
  for (uint64_t p = 0; p < count; p++) {
    CPoint &point = points[p];
    const int64_t begin = firstIndex + static_cast<int64_t>(p * hoursPerPoint);
    const int64_t end = begin + static_cast<int64_t>(hoursPerPoint);
    for (int64_t i = std::max<int64_t>(begin, 0); i < std::min<int64_t>(end, hours); i++) {
      const CChainStats::CHour &hour = table.hour(i);
      point.Blocks += hour.Blocks;
      point.Bytes += hour.Bytes;
      point.Work += hour.Work;
      point.Difficulty += hour.Difficulty;
    }
  }

  xmstream stream;
  reply200(stream);
  size_t offset = startChunk(stream);
  {
    JSON::Object reply(stream);
    reply.addInt("from", from);
    reply.addInt("step", step);
    reply.addInt("count", count);
    reply.addInt("now", now);
    reply.addInt("tip_height", table.tip() ? table.tip()->Height : 0);
    reply.addInt("tip_time", tipTime);
    reply.addInt("first_height", firstHeight);
    reply.addInt("size_before", bytesBefore);
    addNumber(reply, "hashrate_scale", BC::Common::hashrateScale(ChainParams_));
    reply.addString("hashrate_unit", BC::Common::hashrateUnit());
    reply.addField("blocks");
    {
      JSON::Array array(stream);
      for (const CPoint &point: points)
        array.addInt(point.Blocks);
    }
    reply.addField("bytes");
    {
      JSON::Array array(stream);
      for (const CPoint &point: points)
        array.addInt(point.Bytes);
    }
    reply.addField("work");
    {
      JSON::Array array(stream);
      for (const CPoint &point: points)
        addNumber(array, point.Work);
    }
    // The mean over the blocks of the point
    reply.addField("difficulty");
    {
      JSON::Array array(stream);
      for (const CPoint &point: points) {
        if (point.Blocks)
          addNumber(array, point.Difficulty / point.Blocks);
        else
          array.addNull();
      }
    }
  }
  finishChunk(stream, offset);
  aioWrite(Socket_, stream.data(), stream.sizeOf(), afWaitAll, 0, writeCb, this);
}

void BC::Network::HttpApiConnection::onSystemHealth(rapidjson::Document&)
{
  xmstream stream;
  reply200(stream);
  size_t offset = startChunk(stream);

  {
    JSON::Object object(stream);
    object.addString("status", "ok");
    // TODO: get real version
    object.addString("version", "0.1");
    object.addField("node");
    {
      JSON::Object node(stream);
      node.addBoolean("connected", Node_->PeerCount() > 0);
      node.addInt("best_block_height", BlockIndex_.best()->Height);
      node.addString("best_block_hash", BlockIndex_.best()->Header.GetHash().getHexLE());
    }
    object.addInt("time", time(nullptr));
  }

  finishChunk(stream, offset);
  aioWrite(Socket_, stream.data(), stream.sizeOf(), afWaitAll, 0, writeCb, this);
}

void BC::Network::HttpApiConnection::onSystemSummary(rapidjson::Document&)
{
  const BC::Common::BlockIndex *best = BlockIndex_.best();
  const CChainStats::CRecent day = CChainStats::recent(BlockIndex_, best, 86400);
  CChainStats::CSnapshotRef stats = HttpNode_->chainStats().current(BlockIndex_, ChainParams_);

  xmstream stream;
  reply200(stream);
  size_t offset = startChunk(stream);

  {
    JSON::Object object(stream);
    object.addString("coin", BC::Configuration::ProjectName);
    object.addString("symbol", BC::Configuration::TickerName);
    object.addNull("chain");
    object.addInt("best_block_height", best->Height);
    object.addString("best_block_hash", best->Header.GetHash().getHexLE());
    addNumber(object, "difficulty", BC::Common::GetDifficulty(best->Header, ChainParams_));
    // The day before the best block
    if (day.Seconds)
      addNumber(object, "hashrate", day.Work / day.Seconds * BC::Common::hashrateScale(ChainParams_));
    else
      object.addNull("hashrate");
    object.addString("hashrate_unit", BC::Common::hashrateUnit());
    object.addInt("blocks_24h", day.Blocks);
    if (stats.get())
      object.addInt("chain_size_bytes", stats.get()->chainBytes());
    else
      object.addNull("chain_size_bytes");
    object.addNull("price_btc");
    object.addNull("price_usd");
    BC::Mempool::CViewRef mempoolView = Node_->mempool().view();
    if (mempoolView.get()) {
      object.addInt("mempool_tx_count", mempoolView.get()->TxCount);
      object.addInt("mempool_size_bytes", mempoolView.get()->Bytes);
    } else {
      object.addNull("mempool_tx_count");
      object.addNull("mempool_size_bytes");
    }
    object.addNull("circulating_supply");
    object.addNull("addresses_total");
    object.addNull("txs_total");
  }

  finishChunk(stream, offset);
  aioWrite(Socket_, stream.data(), stream.sizeOf(), afWaitAll, 0, writeCb, this);
}

void BC::Network::HttpApiConnection::onTxsByBlockHash(rapidjson::Document&)
{
  replyNotImplemented();
}

void BC::Network::HttpApiConnection::onTxsByBlockHeight(rapidjson::Document&)
{
  replyNotImplemented();
}

void BC::Network::HttpApiConnection::onTxsByTxid(rapidjson::Document &request)
{
  bool isValid = true;
  std::string errorField;
  BC::Proto::TxHashTy txid;
  jsonParseBaseBlob(request, "txid", txid, &isValid, errorField);
  if (!isValid) {
    replyWithError("REQUEST_FORMAT_ERROR", "", errorField, "");
    return;
  }

  // The chain first, then the mempool: a transaction leaves the snapshot when its block comes
  if (!Storage_->TransactionDb_) {
    if (!replyMempoolTx(txid))
      replyWithError("DATABASE_NOT_ENABLED", "", "", "");
    return;
  }

  DB::CQueryTransactionResult queryResult;
  if (!Storage_->TransactionDb_->queryTransaction(txid, BlockIndex_, *BlockDb_, queryResult)) {
    replyWithError("DATABASE_NOT_ENABLED", "", "", "");
    return;
  }
  if (!queryResult.Found) {
    if (!replyMempoolTx(txid))
      replyWithError("TRANSACTION_NOT_FOUND", "", "" ,"");
    return;
  }
  if (queryResult.DataCorrupted) {
    replyWithError("DATABASE_CORRUPTED", "", "" ,"");
    return;
  }

  const BC::Common::BlockIndex *best = BlockIndex_.best();
  BC::Common::BlockIndex *index = BlockIndex_.indexByHash(queryResult.Block);
  // A BIP30 repeat is stored under the block that came first, but the copy that
  // matters is the later one: its outputs are the coins that live. The bytes are
  // the same, only the place differs; both places go into the reply
  if (const BTC::Common::CBIP30Repeat *repeat = bip30Repeat(txid)) {
    if (BC::Common::BlockIndex *repeatIndex = BlockIndex_.indexByHash(repeat->Hash))
      index = repeatIndex;
  }
  if (!index) {
    replyWithError("BLOCK_NOT_FOUND", "", "", queryResult.Block.getHexLE());
    return;
  }

  xmstream stream;
  reply200(stream);
  size_t offset = startChunk(stream);

  {
    JSON::Object reply(stream);
    reply.addField("tx");
    serializeTx(stream, queryResult.Tx, queryResult.LinkedOutputs, index, queryResult.TxNum == 0, best->Height - index->Height + 1);
  }

  finishChunk(stream, offset);
  aioWrite(Socket_, stream.data(), stream.sizeOf(), afWaitAll, 0, writeCb, this);
}

void BC::Network::HttpApiConnection::onTxsLatest(rapidjson::Document&)
{
  replyNotImplemented();
}

// Mempool transactions only for now: the chain has no raw path without txdb
void BC::Network::HttpApiConnection::onTxsRaw(rapidjson::Document &request)
{
  bool isValid = true;
  std::string errorField;
  BC::Proto::TxHashTy txid;
  jsonParseBaseBlob(request, "txid", txid, &isValid, errorField);
  if (!isValid) {
    replyWithError("REQUEST_FORMAT_ERROR", "", errorField, "");
    return;
  }

  BC::Mempool::CViewRef view = Node_->mempool().view();
  const BC::Mempool::CRecord *record = view.get() ? view.get()->find(txid) : nullptr;
  if (!record) {
    replyWithError("TRANSACTION_NOT_FOUND", "", "", "");
    return;
  }

  xmstream raw;
  BC::serialize(raw, *record->Body->Tx);
  xmstream stream;
  reply200(stream);
  size_t offset = startChunk(stream);
  {
    JSON::Object object(stream);
    object.addString("txid", txid.getHexLE());
    object.addString("hex", bin2hexLowerCase(raw.data(), raw.sizeOf()));
  }
  finishChunk(stream, offset);
  aioWrite(Socket_, stream.data(), stream.sizeOf(), afWaitAll, 0, writeCb, this);
}

// The stand's tool for negative tests: the reply is the writer's verdict, with Core's reason
void BC::Network::HttpApiConnection::onTxsSend(rapidjson::Document &request)
{
  bool isValid = true;
  std::string errorField;
  std::string hex;
  jsonParseString(request, "hex", hex, &isValid, errorField);
  if (!isValid || hex.empty() || hex.size() % 2 || !std::all_of(hex.begin(), hex.end(), [](char c) { return isxdigit(static_cast<unsigned char>(c)); })) {
    replyWithError("REQUEST_FORMAT_ERROR", "", "hex", "");
    return;
  }

  if (!Node_->mempool().view().get()) {
    replyWithError("MEMPOOL_NOT_ACTIVE", "", "", "");
    return;
  }

  std::vector<uint8_t> data(hex.size() / 2);
  hex2bin(hex.data(), hex.size(), data.data());
  xmstream input(data.data(), data.size());
  size_t unpackedSize = 0;
  BC::Proto::CTransaction *tx = BC::unpack2<BC::Proto::CTransaction>(input, &unpackedSize);
  if (!tx || input.remaining()) {
    operator delete(tx);
    replyWithError("TX_DECODE_FAILED", "", "hex", "");
    return;
  }

  // The verdict comes on the writer thread; the reference keeps the connection until then. The
  // socket's destructor frees the connection, so the pointer only holds it
  struct CNoDelete { void operator()(HttpApiConnection*) {} };
  intrusive_ptr<HttpApiConnection, CNoDelete> self(this);
  auto reply = [self](BC::Mempool::CVerdict &verdict) {
    xmstream stream;
    self.get()->reply200(stream);
    size_t offset = self.get()->startChunk(stream);
    {
      JSON::Object object(stream);
      object.addString("txid", verdict.TxId.getHexLE());
      // Missing inputs too, as Core's sendrawtransaction: no orphan pool for the API
      object.addString("result", verdict.Result == BC::Mempool::CVerdict::EAccepted ? "accepted" : "rejected");
      if (!verdict.Reason.empty())
        object.addString("reason", verdict.Reason);
      else
        object.addNull("reason");
    }
    self.get()->finishChunk(stream, offset);
    aioWrite(self.get()->Socket_, stream.data(), stream.sizeOf(), afWaitAll, 0, writeCb, self.get());
  };
  // The scripts on this thread, as for a peer's transaction
  BC::Mempool::CPrecheck precheck = Node_->mempool().precheck(*tx);
  if (!Node_->mempool().submit(tx, unpackedSize, std::move(precheck), std::move(reply)))
    replyWithError("MEMPOOL_BUSY", "", "", "");
}

bool BC::Network::HttpApiConnection::replyMempoolTx(const BC::Proto::TxHashTy &txid)
{
  BC::Mempool::CViewRef view = Node_->mempool().view();
  const BC::Mempool::CRecord *record = view.get() ? view.get()->find(txid) : nullptr;
  if (!record)
    return false;

  xmstream stream;
  reply200(stream);
  size_t offset = startChunk(stream);
  {
    JSON::Object reply(stream);
    reply.addField("tx");
    serializeMempoolTx(stream, *record);
  }
  finishChunk(stream, offset);
  aioWrite(Socket_, stream.data(), stream.sizeOf(), afWaitAll, 0, writeCb, this);
  return true;
}

void BC::Network::HttpApiConnection::onRead(AsyncOpStatus status, size_t bytesRead)
{
  if (status != aosSuccess) {
    HttpNode_->removeConnection(this);
    return;
  }

  // What the parser gets is what has arrived: the retained tail at the front of
  // the buffer plus this read. Handing it the whole capacity instead makes it
  // read past the data - a body that came in its own segment is then taken from
  // uninitialized memory
  httpRequestSetBuffer(&ParserState, buffer, oldDataSize + bytesRead);

  switch (httpRequestParse(&ParserState, nullptr, parseCb, this)) {
    case ParserResultOk : {
      // TODO: check keep-alive
      break;
    }

    case ParserResultNeedMoreData : {
      // copy 'tail' to begin of buffer
      oldDataSize = httpRequestDataRemaining(&ParserState);
      if (oldDataSize)
        memcpy(buffer, httpRequestDataPtr(&ParserState), oldDataSize);

      aioRead(Socket_, buffer+oldDataSize, sizeof(buffer)-oldDataSize, afNone, 0, readCb, this);
      break;
    }

    case ParserResultError : {
      HttpNode_->removeConnection(this);
      break;
    }

    case ParserResultCancelled : {
      HttpNode_->removeConnection(this);
      break;
    }
  }
}

void BC::Network::HttpApiConnection::onWrite()
{
  // TODO: check keep alive
  socketShutdown(aioObjectSocket(this->Socket_), SOCKET_SHUTDOWN_READWRITE);
  // The read below lands at the head of the buffer, so nothing is retained in
  // front of it: the tail of the request just answered is not one
  oldDataSize = 0;
  aioRead(Socket_, buffer, sizeof(buffer), afNone, 0, readCb, this);
}

void BC::Network::HttpApiConnection::reply200(xmstream &stream)
{
  const char reply200[] = "HTTP/1.1 200 OK\r\nServer: bcnode\r\nTransfer-Encoding: chunked\r\n\r\n";
  stream.write(reply200, sizeof(reply200)-1);
}

void BC::Network::HttpApiConnection::reply404()
{
  const char reply404[] = "HTTP/1.1 404 Not Found\r\nServer: bcnode\r\nTransfer-Encoding: chunked\r\n\r\n";
  const char html[] = "<html><head><title>Not Found</title></head><body><h1>404 Not Found</h1></body></html>";

  SmallStream<4096> stream;
  stream.write(reply404, sizeof(reply404)-1);

  size_t offset = startChunk(stream);
  stream.write(html);
  finishChunk(stream, offset);

  aioWrite(Socket_, stream.data(), stream.sizeOf(), afWaitAll, 0, writeCb, this);
}

void BC::Network::HttpApiConnection::replyWithError(const std::string &code,
                                                    const std::string &message,
                                                    const std::string &field,
                                                    const std::string &reason)
{
  xmstream stream;
  reply200(stream);
  size_t offset = startChunk(stream);

  {
    JSON::Object object(stream);
    object.addField("error");
    {
      JSON::Object errorObject(stream);
      errorObject.addString("code", code);
      errorObject.addString("message", message);
      errorObject.addField("details");
      {
        JSON::Object detailsObject(stream);
        detailsObject.addString("field", field);
        detailsObject.addString("reason", reason);
      }
    }
  }

  finishChunk(stream, offset);
  aioWrite(Socket_, stream.data(), stream.sizeOf(), afWaitAll, 0, writeCb, this);
}

void BC::Network::HttpApiConnection::serializeBlock(xmstream &stream,
                                                    const BC::Common::BlockIndex *index,
                                                    const BC::Common::CIndexCacheObject *object,
                                                    const BC::Proto::BlockHashTy &hash)
{
  uint32_t bits = xhtobe(index->Header.Bits);

  JSON::Object blockObject(stream);
  blockObject.addInt("height", index->Height);
  blockObject.addString("hash", hash.getHexLE());
  if (index->Prev)
    blockObject.addString("previous_hash", index->Prev->Header.GetHash().getHexLE());
  else
    blockObject.addNull("previous_hash");

  if (index->Next)
    blockObject.addString("next_hash", index->Next->Header.GetHash().getHexLE());
  else
    blockObject.addNull("next_hash");

  blockObject.addInt("timestamp", index->Header.Time);
  blockObject.addString("merkle_root", index->Header.HashMerkleRoot.getHexLE());
  blockObject.addInt("version", index->Header.Version);
  blockObject.addString("bits", bin2hexLowerCase(&bits, sizeof(bits)));
  addNonce(blockObject, index->Header.Nonce);
  blockObject.addInt("size_bytes", index->SerializedBlockSize);
  blockObject.addNull("weight");
  blockObject.addInt("tx_count", object->block()->Vtx.size());
  blockObject.addNull("difficulty");
  // As in Core: the best block has one confirmation, a transaction of the mempool none
  blockObject.addInt("confirmations", BlockIndex_.best()->Height - index->Height + 1);

  int64_t reward = 0;
  BC::Proto::CTransaction &coinbase = object->block()->Vtx[0];
  for (const auto &txOut : coinbase.TxOut)
    reward += txOut.Value;

  blockObject.addString("reward", FormatMoney(reward, BC::Configuration::RationalPartSize));
  blockObject.addNull("fees_total");
  blockObject.addBoolean("is_orphan", !index->hasFlags(BFOnChain));
}

const BTC::Common::CBIP30Repeat *BC::Network::HttpApiConnection::bip30Repeat(const BC::Proto::TxHashTy &txid) const
{
  // Two entries on Bitcoin, none anywhere else
  for (const auto &repeat: ChainParams_.BIP30Repeats) {
    if (repeat.TxId == txid)
      return &repeat;
  }

  return nullptr;
}

void BC::Network::HttpApiConnection::serializeTx(xmstream &stream,
                                                 const BC::Proto::CTransaction &tx,
                                                 const BC::Proto::CTxLinkedOutputs &txOutputs,
                                                 const BC::Common::BlockIndex *index,
                                                 bool isCoinbase,
                                                 uint64_t confirmations,
                                                 const BC::Proto::BalanceType *balanceAfter)
{
  JSON::Object txObject(stream);

  int64_t valueIn = 0;
  int64_t valueOut = 0;
  int64_t fee = 0;
  for (const auto &txOut: tx.TxOut)
    valueOut += txOut.Value;

  if (!isCoinbase) {
    for (const auto &linkedTxin: txOutputs.TxIn) {
      BC::Script::CUnspentOutputInfo *outputInfo = (BC::Script::CUnspentOutputInfo*)linkedTxin.data();
      valueIn += outputInfo->Value;
    }
    fee = valueIn - valueOut;
  }

  const BC::Proto::TxHashTy txid = tx.getTxId();

  // "spent by" for every output at once. Without spentdb the fields below stay
  // null: the reply keeps its shape whatever the node is configured with
  std::vector<DB::CQuerySpentResult> spent;
  if (Storage_->SpentDb_)
    Storage_->SpentDb_->querySpentOutputs(txid, static_cast<uint32_t>(tx.TxOut.size()), spent);

  txObject.addString("txid", txid.getHexLE());
  txObject.addString("hash", tx.getWTxid().getHexLE());
  txObject.addString("block_hash", index->Header.GetHash().getHexLE());
  txObject.addInt("block_height", index->Height);
  txObject.addInt("timestamp", index->Header.Time);
  txObject.addInt("size_bytes", BC::Io<BC::Proto::CTransaction>::getSerializedSize(tx, true));
  txObject.addInt("version", tx.Version);
  txObject.addInt("locktime", tx.LockTime);
  txObject.addInt("confirmations", confirmations);
  txObject.addString("value_in", FormatMoney(valueIn, BC::Configuration::RationalPartSize));
  txObject.addString("value_out", FormatMoney(valueOut, BC::Configuration::RationalPartSize));
  txObject.addString("fee", FormatMoney(fee, BC::Configuration::RationalPartSize));
  // Set for the addresses/txs context only: the address balance right after this tx
  if (balanceAfter)
    txObject.addString("balance_after", FormatMoney(*balanceAfter, BC::Configuration::RationalPartSize));

  // Only a BIP30 repeat has more than one place in the chain: the same transaction
  // sits in two blocks, and the coins of the earlier copy are dead - the later one
  // overwrote them with identical outputs. For everyone else block_hash is the whole
  // answer and the field is absent
  if (const BTC::Common::CBIP30Repeat *repeat = bip30Repeat(txid)) {
    txObject.addField("inclusions");
    JSON::Array inclusionsArray(stream);
    auto inclusion = [&](const BC::Proto::BlockHashTy &hash, uint32_t height, bool superseded) {
      inclusionsArray.addField();
      JSON::Object inclusionObject(stream);
      inclusionObject.addString("block_hash", hash.getHexLE());
      inclusionObject.addInt("block_height", height);
      inclusionObject.addBoolean("superseded", superseded);
    };

    // The repeat destroyed the outputs of the copy below it
    inclusion(repeat->TwinHash, repeat->TwinHeight, true);
    inclusion(repeat->Hash, repeat->Height, false);
  }

  txObject.addField("inputs");
  {
    JSON::Array inputsArray(stream);
    for (size_t i = 0; i < tx.TxIn.size(); i++) {
      const BC::Proto::CTxIn &txin = tx.TxIn[i];
      const auto &linkedTxin = txOutputs.TxIn[i];
      std::string address58;
      BC::Script::CAddress address;
      int64_t value = 0;

      if (!isCoinbase) {
        BC::Script::CUnspentOutputInfo *outputInfo = (BC::Script::CUnspentOutputInfo*)linkedTxin.data();
        if (BC::Script::extractAddress(*outputInfo, address))
          address58 = BC::Script::addressToString(address, ChainParams_.PublicKeyPrefix, ChainParams_.ScriptPrefix, ChainParams_.Bech32Prefix);
        value = outputInfo->Value;
      }

      inputsArray.addField();
      {
        JSON::Object inputObject(stream);
        inputObject.addString("txid", txin.PreviousOutputHash.getHexLE());
        inputObject.addInt("vout_index", txin.PreviousOutputIndex);
        if (!address58.empty())
          inputObject.addString("address", address58);
        else
          inputObject.addNull("address");

        if (!isCoinbase) {
          inputObject.addString("value", FormatMoney(value, BC::Configuration::RationalPartSize));
        } else {
          inputObject.addNull("value");
        }

        inputObject.addBoolean("coinbase", isCoinbase);
      }
    }
  }
  txObject.addField("outputs");
  {
    JSON::Array outputsArray(stream);
    for (size_t i = 0; i < tx.TxOut.size(); i++) {
      std::string address58;
      BC::Script::CAddress address;
      const BC::Proto::CTxOut &txOut = tx.TxOut[i];

      if (BC::Script::extractAddress(txOut, address))
        address58 = BC::Script::addressToString(address, ChainParams_.PublicKeyPrefix, ChainParams_.ScriptPrefix, ChainParams_.Bech32Prefix);

      outputsArray.addField();
      {
        JSON::Object outputObject(stream);
        outputObject.addInt("index", i);
        if (!address58.empty())
          outputObject.addString("address", address58);
        else
          outputObject.addNull("address");
        outputObject.addString("value", FormatMoney(txOut.Value, BC::Configuration::RationalPartSize));
        outputObject.addString("script_pub_key", bin2hexLowerCase(txOut.PkScript.begin(), txOut.PkScript.size()));

        if (i < spent.size() && spent[i].Found) {
          outputObject.addBoolean("spent", true);
          outputObject.addString("spent_in_txid", spent[i].Value.SpentBy.getHexLE());
          outputObject.addInt("spent_in_input", spent[i].Value.InputIndex);
          outputObject.addInt("spent_at_height", spent[i].Value.Height);
        } else {
          // No spentdb: unknown, not unspent
          if (Storage_->SpentDb_)
            outputObject.addBoolean("spent", false);
          else
            outputObject.addNull("spent");
          outputObject.addNull("spent_in_txid");
          outputObject.addNull("spent_in_input");
          outputObject.addNull("spent_at_height");
        }
      }
    }
  }
}

// What a mempool body knows: the inputs without the values and addresses of what they spend
void BC::Network::HttpApiConnection::serializeMempoolTx(xmstream &stream, const BC::Mempool::CRecord &record)
{
  const BC::Mempool::CTxBody &body = *record.Body;
  const BC::Proto::CTransaction &tx = *body.Tx;
  int64_t valueOut = 0;
  for (const auto &txOut: tx.TxOut)
    valueOut += txOut.Value;

  JSON::Object txObject(stream);
  txObject.addString("txid", body.TxId.getHexLE());
  txObject.addString("hash", body.WTxId.getHexLE());
  txObject.addNull("block_hash");
  txObject.addNull("block_height");
  txObject.addInt("timestamp", body.Time);
  txObject.addInt("size_bytes", body.Size);
  txObject.addInt("vsize", body.VSize);
  txObject.addInt("version", tx.Version);
  txObject.addInt("locktime", tx.LockTime);
  txObject.addInt("confirmations", 0);
  txObject.addString("value_in", FormatMoney(valueOut + body.Fee, BC::Configuration::RationalPartSize));
  txObject.addString("value_out", FormatMoney(valueOut, BC::Configuration::RationalPartSize));
  txObject.addString("fee", FormatMoney(body.Fee, BC::Configuration::RationalPartSize));
  txObject.addInt("mempool_sequence", body.Sequence);
  txObject.addBoolean("verified", record.Flags & BC::Mempool::ERecordVerified);

  txObject.addField("inputs");
  {
    JSON::Array inputsArray(stream);
    for (const auto &txin: tx.TxIn) {
      inputsArray.addField();
      JSON::Object inputObject(stream);
      inputObject.addString("txid", txin.PreviousOutputHash.getHexLE());
      inputObject.addInt("vout_index", txin.PreviousOutputIndex);
    }
  }

  txObject.addField("outputs");
  {
    JSON::Array outputsArray(stream);
    for (size_t i = 0; i < tx.TxOut.size(); i++) {
      const BC::Proto::CTxOut &txOut = tx.TxOut[i];
      BC::Script::CAddress address;
      outputsArray.addField();
      JSON::Object outputObject(stream);
      outputObject.addInt("index", i);
      if (BC::Script::extractAddress(txOut, address))
        outputObject.addString("address", BC::Script::addressToString(address, ChainParams_.PublicKeyPrefix, ChainParams_.ScriptPrefix, ChainParams_.Bech32Prefix));
      else
        outputObject.addNull("address");
      outputObject.addString("value", FormatMoney(txOut.Value, BC::Configuration::RationalPartSize));
      outputObject.addString("script_pub_key", bin2hexLowerCase(txOut.PkScript.begin(), txOut.PkScript.size()));
    }
  }
}

size_t BC::Network::HttpApiConnection::startChunk(xmstream &stream)
{
  size_t offset = stream.offsetOf();
  stream.write("00000000\r\n", 10);
  return offset;
}

void BC::Network::HttpApiConnection::finishChunk(xmstream &stream, size_t offset)
{
  char hex[16];
  char finishData[] = "\r\n0\r\n\r\n";
  snprintf(hex, sizeof(hex), "%08x", static_cast<unsigned>(stream.offsetOf() - offset - 10));
  memcpy(stream.data<uint8_t>() + offset, hex, 8);
  stream.write(finishData, sizeof(finishData));
}

// HttpApiNode

void BC::Network::HttpApiNode::acceptCb(AsyncOpStatus status, aioObject *object, HostAddress address, socketTy socketFd, void *arg)
{
  if (status == aosSuccess)
    static_cast<HttpApiNode*>(arg)->onAccept(address, newSocketIo(aioGetBase(object), socketFd));
  else
    LOG_F(ERROR, "HTTP api accept connection failed");
  aioAccept(object, 0, acceptCb, arg);
}



bool BC::Network::HttpApiNode::init(BlockInMemoryIndex *blockIndex, BC::Common::ChainParams *chainParams, BlockDatabase *blockDb, BC::Network::Node *node, BC::DB::Archive &storage, asyncBase *mainBase, HostAddress localAddress)
{
  BlockIndex_ = blockIndex;
  ChainParams_ = chainParams;
  BlockDb_ = blockDb;
  Node_ = node;
  Storage_ = &storage;
  LocalAddress = localAddress;

  // The whole chain once, before a request may come: later ones only add the new blocks
  {
    auto started = std::chrono::steady_clock::now();
    CChainStats::CSnapshotRef stats = ChainStats_.current(*blockIndex, *chainParams);
    const CChainStats::CSnapshot &table = *stats.get();
    LOG_F(INFO, "Chain statistics: %u hours up to block %u in %.3f seconds",
          table.hours(),
          table.tip() ? table.tip()->Height : 0,
          std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count());
  }

  char addressAsString[64];
  {
    struct in_addr a;
    a.s_addr = LocalAddress.ipv4;
    snprintf(addressAsString, sizeof(addressAsString), "%s:%u", inet_ntoa(a), static_cast<unsigned>(LocalAddress.port));
  }

  socketTy socketFd = socketCreate(AF_INET, SOCK_STREAM, IPPROTO_TCP, 1);
  socketReuseAddr(socketFd);
  if (socketBind(socketFd, &LocalAddress) != 0) {
    LOG_F(ERROR, "Can't start HTTP API server at address %s (bind error; address already used)", addressAsString);
    socketClose(socketFd);
    return false;
  }

  if (socketListen(socketFd) != 0) {
    LOG_F(ERROR, "Can't start HTTP API server at address %s (listen error)", addressAsString);
    socketClose(socketFd);
    return false;
  }

  ServerSocket = newSocketIo(mainBase, socketFd);
  aioAccept(ServerSocket, 0, acceptCb, this);
  LOG_F(INFO, "HTTP Api server started at %s", addressAsString);
  return true;
}

void BC::Network::HttpApiNode::onAccept(HostAddress address, aioObject *socket)
{
  HttpApiConnection *connection = new HttpApiConnection(*BlockIndex_, *ChainParams_, *BlockDb_, *Node_, *Storage_, this, address, socket);
  connection->start();
}

void BC::Network::HttpApiNode::removeConnection(HttpApiConnection *connection)
{
  if (connection->Deleted_++ == 0)
    deleteAioObject(connection->Socket_);
}

}
}
