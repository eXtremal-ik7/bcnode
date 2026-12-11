// Copyright (c) 2026 Ivan K.
// Copyright (c) 2026 The BCNode developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#pragma once

#include <stdint.h>

// Apart from db/utxodb.h: the chainstate checks of a coin read the words the linked outputs carry
namespace BC {
namespace DB {

// Coin metadata beside every output: maturity, BIP68 and the age rule of
// readers that lag behind the database
enum EUtxoFlag : uint8_t {
  EUtxoCoinbase = 1,
  // An MWEB peg-out: a HogEx output past the first (the HogAddr)
  EUtxoPegout = 2,
  // Put back by a disconnect, so it may be spent on the branch a lagging reader stands on
  EUtxoRestored = 4
};

// The coin word: (creationHeight << 3) | EUtxoFlag. The on-disk suffix and the
// linked outputs carry it as is
static constexpr unsigned UtxoFlagBits = 3;
static inline uint32_t utxoMeta(uint32_t height, unsigned flags) { return (height << UtxoFlagBits) | flags; }
static inline uint32_t utxoMetaHeight(uint32_t meta) { return meta >> UtxoFlagBits; }
static inline uint8_t utxoMetaFlags(uint32_t meta) { return static_cast<uint8_t>(meta & ((1u << UtxoFlagBits) - 1)); }

}
}
