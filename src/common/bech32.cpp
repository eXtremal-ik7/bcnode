// Copyright (c) 2017, 2021 Pieter Wuille
// Copyright (c) 2026 The BCNode developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include "bech32.h"
#include <array>

namespace {

const char Charset[] = "qpzry9x8gf2tvdw0s3jn54khce6mua7l";

const int8_t CharsetRev[128] = {
    -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
    -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
    -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
    15, -1, 10, 17, 21, 20, 26, 30,  7,  5, -1, -1, -1, -1, -1, -1,
    -1, 29, -1, 24, 13, 25,  9,  8, 23, -1, 18, 22, 31, 27, 19, -1,
     1,  0,  3, 16, 11, 28, 12, 14,  6,  4,  2, -1, -1, -1, -1, -1,
    -1, 29, -1, 24, 13, 25,  9,  8, 23, -1, 18, 22, 31, 27, 19, -1,
     1,  0,  3, 16, 11, 28, 12, 14,  6,  4,  2, -1, -1, -1, -1, -1
};

constexpr uint32_t Bech32Const = 1;
constexpr uint32_t Bech32mConst = 0x2bc830a3;

// What the five bits pushed out of the checksum fold back into it
constexpr std::array<uint32_t, 32> PolymodTable = [] {
  constexpr uint32_t Generator[5] = {0x3b6a57b2, 0x26508e6d, 0x1ea119fa, 0x3d4233dd, 0x2a1462b3};
  std::array<uint32_t, 32> table{};
  for (unsigned top = 0; top < 32; top++) {
    for (unsigned i = 0; i < 5; i++)
      table[top] ^= (top >> i) & 1 ? Generator[i] : 0;
  }
  return table;
}();

inline uint32_t polymod(uint32_t chk, uint8_t value)
{
  return ((chk & 0x1ffffff) << 5 ^ value) ^ PolymodTable[chk >> 25];
}

uint32_t polymodHrp(const std::string &hrp)
{
  uint32_t chk = 1;
  for (char c: hrp)
    chk = polymod(chk, static_cast<uint8_t>(c) >> 5);
  chk = polymod(chk, 0);
  for (char c: hrp)
    chk = polymod(chk, c & 31);
  return chk;
}

// Five bit values into bytes, the padding checked (BIP173 reference)
bool toBytes(const uint8_t *in, size_t inSize, std::vector<uint8_t> &out)
{
  uint32_t acc = 0;
  unsigned bits = 0;
  for (size_t i = 0; i < inSize; i++) {
    acc = ((acc << 5) | in[i]) & 0xfff;
    bits += 5;
    if (bits >= 8) {
      bits -= 8;
      out.push_back((acc >> bits) & 0xff);
    }
  }
  return bits < 5 && !((acc << (8 - bits)) & 0xff);
}

// Charset/case/layout check plus checksum evaluation; which variant matched is
// returned through checksumConst
bool decode(const std::string &address, std::string &hrp, std::vector<uint8_t> &values, uint32_t *checksumConst)
{
  if (address.size() > 90)
    return false;

  bool hasLower = false, hasUpper = false;
  for (char c: address) {
    if (c < 33 || c > 126)
      return false;
    hasLower |= (c >= 'a' && c <= 'z');
    hasUpper |= (c >= 'A' && c <= 'Z');
  }
  if (hasLower && hasUpper)
    return false;

  size_t pos = address.rfind('1');
  if (pos == std::string::npos || pos == 0 || pos + 7 > address.size())
    return false;

  hrp.clear();
  for (size_t i = 0; i < pos; i++) {
    char c = address[i];
    hrp.push_back(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c);
  }

  values.clear();
  for (size_t i = pos + 1; i < address.size(); i++) {
    int8_t rev = CharsetRev[static_cast<uint8_t>(address[i]) & 0x7f];
    if (rev == -1)
      return false;
    values.push_back(rev);
  }

  uint32_t mod = polymodHrp(hrp);
  for (uint8_t value: values)
    mod = polymod(mod, value);
  if (mod != Bech32Const && mod != Bech32mConst)
    return false;

  *checksumConst = mod;
  values.resize(values.size() - 6);
  return true;
}

}

namespace Bech32 {

std::string encodeSegwitAddress(const std::string &hrp, unsigned witnessVersion, const uint8_t *program, size_t programSize)
{
  if (witnessVersion > 16 || programSize < 2 || programSize > 40)
    return std::string();

  std::string result;
  result.reserve(hrp.size() + 2 + (programSize * 8 + 4) / 5 + 6);
  result = hrp;
  result.push_back('1');
  uint32_t mod = polymodHrp(hrp);
  auto put = [&](uint8_t value) {
    mod = polymod(mod, value);
    result.push_back(Charset[value]);
  };

  put(static_cast<uint8_t>(witnessVersion));
  uint32_t acc = 0;
  unsigned bits = 0;
  for (size_t i = 0; i < programSize; i++) {
    acc = (acc << 8 | program[i]) & 0xfff;
    for (bits += 8; bits >= 5; ) {
      bits -= 5;
      put((acc >> bits) & 31);
    }
  }
  if (bits)
    put((acc << (5 - bits)) & 31);

  for (int i = 0; i < 6; i++)
    mod = polymod(mod, 0);
  mod ^= witnessVersion == 0 ? Bech32Const : Bech32mConst;
  for (int i = 0; i < 6; i++)
    result.push_back(Charset[(mod >> (5 * (5 - i))) & 31]);
  return result;
}

bool decodeSegwitAddress(const std::string &hrp, const std::string &address, unsigned *witnessVersion, std::vector<uint8_t> &program)
{
  std::string decodedHrp;
  std::vector<uint8_t> values;
  uint32_t checksumConst;
  if (!decode(address, decodedHrp, values, &checksumConst) || decodedHrp != hrp || values.empty())
    return false;

  unsigned version = values[0];
  if (version > 16 || (version == 0 ? checksumConst != Bech32Const : checksumConst != Bech32mConst))
    return false;

  program.clear();
  if (!toBytes(values.data() + 1, values.size() - 1, program))
    return false;
  if (program.size() < 2 || program.size() > 40 || (version == 0 && program.size() != 20 && program.size() != 32))
    return false;

  *witnessVersion = version;
  return true;
}

}
