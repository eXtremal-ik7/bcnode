#pragma once

#include "p2putils/xmstream.h"
#include <charconv>
#include <cmath>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <string>
#include <string_view>
#include <type_traits>

namespace JSON {

// The writers below put a value at out, where there is room for it, and return its end

static constexpr size_t MaxIntSize = 24;
static constexpr size_t MaxDoubleSize = 328;

template<typename T>
static inline char *writeInt(char *out, T number)
{
  if constexpr (std::is_integral_v<T>)
    return std::to_chars(out, out + MaxIntSize, number).ptr;
  else
    return out + xitoa(number, out);
}

// What "%lf" prints. A difficulty is a large number with a short binary fraction: its six decimal
// digits come out of integers, exactly and rounded as printf does
static inline char *writeDouble(char *out, double number)
{
  if (number >= 0 && number < 9007199254740992.0) {
    static constexpr double FractionUnit = 1125899906842624.0; // 2^50
    uint64_t integer = static_cast<uint64_t>(number);
    const double scaled = (number - static_cast<double>(integer)) * FractionUnit;
    const uint64_t fraction = static_cast<uint64_t>(scaled);
    if (static_cast<double>(fraction) == scaled && !std::signbit(number)) {
      // fraction * 10^6 / 2^50, the common 2^6 taken out: the product fits 64 bits
      const uint64_t product = fraction * 15625;
      const uint64_t rest = product & ((1ull << 44) - 1);
      uint64_t digits = product >> 44;
      if (rest > 1ull << 43 || (rest == 1ull << 43 && (digits & 1)))
        digits++;
      if (digits == 1000000) {
        digits = 0;
        integer++;
      }
      out = std::to_chars(out, out + MaxIntSize, integer).ptr;
      // The one put in front keeps the leading zeros, and gives its place to the point
      char *end = std::to_chars(out, out + 7, digits + 1000000).ptr;
      *out = '.';
      return end;
    }
  }
  return out + snprintf(out, MaxDoubleSize, "%lf", number);
}

static inline char *writeHex(char *out, const void *data, size_t size, bool upperCase = false)
{
  const char *digits = upperCase ? "0123456789ABCDEF" : "0123456789abcdef";
  const uint8_t *in = static_cast<const uint8_t*>(data);
  for (size_t i = 0; i < size; i++) {
    *out++ = digits[in[i] >> 4];
    *out++ = digits[in[i] & 0xF];
  }
  return out;
}

static inline char *writeText(char *out, std::string_view text)
{
  memcpy(out, text.data(), text.size());
  return out + text.size();
}

template<typename F>
static inline char *writeQuoted(char *out, F write)
{
  *out++ = '\"';
  out = write(out);
  *out++ = '\"';
  return out;
}

// A field or an element goes to the stream in one piece, with room for the longest value it may
// have. The names are literals: their lengths are known to the compiler
class Object {
public:
  Object(xmstream &stream) : Stream_(stream) { stream.write('{'); }
  ~Object() {
    Stream_.write('}');
    Stream_.truncate();
  }

  // write(out) puts a value of maxSize bytes at most and returns its end
  template<size_t N, typename F>
  void addValue(const char (&name)[N], size_t maxSize, F write) {
    const size_t size = N + 3 + maxSize;
    char *begin = Stream_.reserve<char>(size);
    char *out = begin;
    if (HasFields_)
      *out++ = ',';
    HasFields_ = true;
    *out++ = '\"';
    memcpy(out, name, N - 1);
    out += N - 1;
    *out++ = '\"';
    *out++ = ':';
    out = write(out);
    Stream_.seek(out - begin - static_cast<ssize_t>(size));
  }

  template<size_t N, typename F>
  void addQuoted(const char (&name)[N], size_t maxSize, F write) {
    addValue(name, maxSize + 2, [&](char *out) { return writeQuoted(out, write); });
  }

  template<size_t N, typename T>
  void addInt(const char (&name)[N], T number) {
    addValue(name, MaxIntSize, [&](char *out) { return writeInt(out, number); });
  }

  template<size_t N, typename T>
  void addIntHex(const char (&name)[N], T number, bool leadingZeroes = true, bool zeroxPrefix = false, bool upperCase = false) {
    addQuoted(name, MaxIntSize, [&](char *out) { return out + xitoah(number, out, leadingZeroes, zeroxPrefix, upperCase); });
  }

  template<size_t N>
  void addDouble(const char (&name)[N], double number) {
    addValue(name, MaxDoubleSize, [&](char *out) { return writeDouble(out, number); });
  }

  template<size_t N>
  void addString(const char (&name)[N], std::string_view value) {
    addQuoted(name, value.size(), [&](char *out) { return writeText(out, value); });
  }

  template<size_t N>
  void addString(const char (&name)[N], const void *value, size_t size) {
    addString(name, std::string_view(static_cast<const char*>(value), size));
  }

  template<size_t N>
  void addHex(const char (&name)[N], const void *data, size_t size, bool zeroxPrefix = false, bool upperCase = false) {
    addQuoted(name, size * 2 + 2, [&](char *out) {
      return writeHex(zeroxPrefix ? writeText(out, "0x") : out, data, size, upperCase);
    });
  }

  template<size_t N>
  void addBoolean(const char (&name)[N], bool value) {
    addValue(name, 5, [&](char *out) { return writeText(out, value ? "true" : "false"); });
  }

  template<size_t N>
  void addNull(const char (&name)[N]) {
    addValue(name, 4, [](char *out) { return writeText(out, "null"); });
  }

  void addCustom(std::string_view name, std::string_view value) {
    addField(name);
    Stream_.write(value.data(), value.size());
  }

  template<size_t N>
  void addField(const char (&name)[N]) {
    addValue(name, 0, [](char *out) { return out; });
  }

  // For a name that is not a literal
  void addField(std::string_view name) {
    if (HasFields_)
      Stream_.write(',');
    HasFields_ = true;

    Stream_.write('\"');
    Stream_.write(name.data(), name.size());
    Stream_.write("\":");
  }

  // For a value nested in the field just added
  xmstream &stream() { return Stream_; }

private:
  xmstream &Stream_;
  bool HasFields_ = false;
};

class Array {
public:
  Array(xmstream &stream) : Stream_(stream) { stream.write('['); }
  ~Array() {
    Stream_.write(']');
    Stream_.truncate();
  }

  // As in Object
  template<typename F>
  void addValue(size_t maxSize, F write) {
    const size_t size = 1 + maxSize;
    char *begin = Stream_.reserve<char>(size);
    char *out = begin;
    if (HasFields_)
      *out++ = ',';
    HasFields_ = true;
    out = write(out);
    Stream_.seek(out - begin - static_cast<ssize_t>(size));
  }

  template<typename F>
  void addQuoted(size_t maxSize, F write) {
    addValue(maxSize + 2, [&](char *out) { return writeQuoted(out, write); });
  }

  template<typename T>
  void addInt(T number) {
    addValue(MaxIntSize, [&](char *out) { return writeInt(out, number); });
  }

  template<typename T>
  void addIntHex(T number, bool leadingZeroes = true, bool zeroxPrefix = false, bool upperCase = false) {
    addQuoted(MaxIntSize, [&](char *out) { return out + xitoah(number, out, leadingZeroes, zeroxPrefix, upperCase); });
  }

  void addDouble(double number) {
    addValue(MaxDoubleSize, [&](char *out) { return writeDouble(out, number); });
  }

  void addString(std::string_view value) {
    addQuoted(value.size(), [&](char *out) { return writeText(out, value); });
  }

  void addString(const void *value, size_t size) {
    addString(std::string_view(static_cast<const char*>(value), size));
  }

  void addHex(const void *data, size_t size, bool zeroxPrefix = false, bool upperCase = false) {
    addQuoted(size * 2 + 2, [&](char *out) {
      return writeHex(zeroxPrefix ? writeText(out, "0x") : out, data, size, upperCase);
    });
  }

  void addBoolean(bool value) {
    addValue(5, [&](char *out) { return writeText(out, value ? "true" : "false"); });
  }

  void addNull() {
    addValue(4, [](char *out) { return writeText(out, "null"); });
  }

  void addCustom(std::string_view value) {
    addValue(value.size(), [&](char *out) { return writeText(out, value); });
  }

  void addField() {
    if (HasFields_)
      Stream_.write(',');
    HasFields_ = true;
  }

private:
  xmstream &Stream_;
  bool HasFields_ = false;
};

}
