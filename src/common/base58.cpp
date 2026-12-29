// Copyright (c) 2009-2010 Satoshi Nakamoto
// Copyright (c) 2009-2018 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include "base58.h"
#include <array>
#include <ctype.h>
#include <iterator>
#include <stdint.h>
#include <string.h>

/** All alphanumeric characters except for "0", "I", "O", and "l" */
static const char pszBase58[] = "123456789ABCDEFGHJKLMNPQRSTUVWXYZabcdefghijkmnopqrstuvwxyz";

// The value of a character, -1 for one outside the alphabet
static constexpr std::array<int8_t, 256> Base58Digits = [] {
    std::array<int8_t, 256> digits{};
    digits.fill(-1);
    for (int i = 0; i < 58; i++)
        digits[static_cast<unsigned char>("123456789ABCDEFGHJKLMNPQRSTUVWXYZabcdefghijkmnopqrstuvwxyz"[i])] = static_cast<int8_t>(i);
    return digits;
}();

// Five digits at a time: 58^5 fits 32 bits, and its product with a 32 bit word fits 64
static constexpr int DigitsPerLimb = 5;
static constexpr uint32_t LimbBase = 58 * 58 * 58 * 58 * 58;

namespace {

// 32 bit words of a number, the lowest first. An address needs no memory from the heap
class CLimbs {
public:
    explicit CLimbs(size_t capacity) {
        if (capacity > std::size(Local_)) {
            Heap_.resize(capacity);
            Data_ = Heap_.data();
        }
    }

    // this = this * multiplier + carry in the base given; 2^32 when it is zero
    template<uint32_t Base>
    void mulAdd(uint64_t multiplier, uint64_t carry) {
        constexpr uint64_t base = Base ? Base : 1ull << 32;
        for (size_t i = 0; i < Size_; i++) {
            carry += Data_[i] * multiplier;
            Data_[i] = static_cast<uint32_t>(carry % base);
            carry /= base;
        }
        for (; carry; carry /= base)
            Data_[Size_++] = static_cast<uint32_t>(carry % base);
    }

    size_t size() const { return Size_; }
    uint32_t operator[](size_t i) const { return Data_[i]; }

private:
    uint32_t Local_[32];
    std::vector<uint32_t> Heap_;
    uint32_t *Data_ = Local_;
    size_t Size_ = 0;
};

}

bool DecodeBase58(const char* psz, std::vector<unsigned char>& vch)
{
    // Skip leading spaces.
    while (*psz && isspace(static_cast<unsigned char>(*psz)))
        psz++;
    // Skip and count leading '1's.
    size_t zeroes = 0;
    while (*psz == '1') {
        zeroes++;
        psz++;
    }

    CLimbs limbs(strlen(psz) / DigitsPerLimb + 2);
    while (*psz && !isspace(static_cast<unsigned char>(*psz))) {
        uint32_t multiplier = 1;
        uint32_t value = 0;
        for (int i = 0; i < DigitsPerLimb && *psz && !isspace(static_cast<unsigned char>(*psz)); i++, psz++) {
            const int digit = Base58Digits[static_cast<unsigned char>(*psz)];
            if (digit < 0)
                return false;
            value = value * 58 + digit;
            multiplier *= 58;
        }
        limbs.mulAdd<0>(multiplier, value);
    }
    // Skip trailing spaces.
    while (isspace(static_cast<unsigned char>(*psz)))
        psz++;
    if (*psz != 0)
        return false;

    vch.clear();
    vch.reserve(zeroes + limbs.size() * 4);
    vch.assign(zeroes, 0x00);
    bool significant = false;
    for (size_t i = limbs.size(); i-- > 0; ) {
        for (int shift = 24; shift >= 0; shift -= 8) {
            const uint8_t byte = static_cast<uint8_t>(limbs[i] >> shift);
            significant |= byte != 0;
            if (significant)
                vch.push_back(byte);
        }
    }
    return true;
}

std::string EncodeBase58(const unsigned char* pbegin, const unsigned char* pend)
{
    // Skip & count leading zeroes.
    size_t zeroes = 0;
    while (pbegin != pend && *pbegin == 0) {
        pbegin++;
        zeroes++;
    }

    CLimbs limbs((pend - pbegin) * 138 / 100 / DigitsPerLimb + 2);
    while (pbegin != pend) {
        // The first word takes what does not divide by four
        uint32_t word = 0;
        const size_t size = (pend - pbegin - 1) % 4 + 1;
        for (size_t i = 0; i < size; i++)
            word = word << 8 | *pbegin++;
        limbs.mulAdd<LimbBase>(1ull << 8 * size, word);
    }

    std::string str(zeroes + limbs.size() * DigitsPerLimb, '1');
    char *out = str.data() + zeroes;
    for (size_t i = limbs.size(); i-- > 0; ) {
        char digits[DigitsPerLimb];
        uint32_t limb = limbs[i];
        for (int k = DigitsPerLimb; k-- > 0; limb /= 58)
            digits[k] = pszBase58[limb % 58];
        // Only the highest limb begins with zeroes that are not a part of the number
        int skip = 0;
        if (i + 1 == limbs.size()) {
            while (digits[skip] == '1')
                skip++;
        }
        memcpy(out, digits + skip, DigitsPerLimb - skip);
        out += DigitsPerLimb - skip;
    }
    str.resize(out - str.data());
    return str;
}

std::string EncodeBase58(const std::vector<unsigned char>& vch)
{
    return EncodeBase58(vch.data(), vch.data() + vch.size());
}

bool DecodeBase58(const std::string& str, std::vector<unsigned char>& vchRet)
{
    return DecodeBase58(str.c_str(), vchRet);
}
