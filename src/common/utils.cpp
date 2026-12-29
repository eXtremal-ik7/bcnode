#include "utils.h"
#include <inttypes.h>
#include <stdarg.h>
#include <string.h>
#include <charconv>

std::string vstrprintf(const char *format, va_list ap)
{
  char buffer[50000];
  char* p = buffer;
  int limit = sizeof(buffer);
  int ret;
  for (;;)
  {
    va_list arg_ptr;
    va_copy(arg_ptr, ap);
#ifdef WIN32
    ret = _vsnprintf(p, limit, format, arg_ptr);
#else
    ret = vsnprintf(p, limit, format, arg_ptr);
#endif
    va_end(arg_ptr);
    if (ret >= 0 && ret < limit)
      break;
    if (p != buffer)
      delete[] p;
    limit *= 2;
    p = new char[limit];
    if (p == NULL)
      throw std::bad_alloc();
  }
  std::string str(p, p+ret);
  if (p != buffer)
    delete[] p;
  return str;
}

std::string real_strprintf(const std::string &format, int dummy, ...)
{
  va_list arg_ptr;
  va_start(arg_ptr, dummy);
  std::string str = vstrprintf(format.c_str(), arg_ptr);
  va_end(arg_ptr);
  return str;
}

// The part of a coin after the point, without the zeros at its end
static char *formatFraction(char *out, uint64_t remainder, int64_t rationalPartSize)
{
  if (!remainder)
    return out;
  // The one put in front keeps the leading zeros, and gives its place to the point
  char *end = std::to_chars(out, out + 20, remainder + static_cast<uint64_t>(rationalPartSize)).ptr;
  *out = '.';
  while (end[-1] == '0')
    end--;
  return end;
}

static char *formatUnsignedMoney(char *out, uint64_t n, int64_t rationalPartSize)
{
  out = std::to_chars(out, out + 20, n / rationalPartSize).ptr;
  return formatFraction(out, n % rationalPartSize, rationalPartSize);
}

char *formatMoney(char *out, int64_t n, int64_t rationalPartSize)
{
  if (n < 0)
    *out++ = '-';
  return formatUnsignedMoney(out, n < 0 ? 0 - static_cast<uint64_t>(n) : n, rationalPartSize);
}

char *formatMoney(char *out, const UInt<128> &value, int64_t rationalPartSize)
{
  // The MSB reads as a sign: no real value gets near 2^127, so a wrapped
  // (corrupted) counter shows as the minus it is instead of a huge number
  const bool negative = value.isNegative();
  const UInt<128> n = negative ? -value : value;
  if (negative)
    *out++ = '-';
  if (!n.data()[1])
    return formatUnsignedMoney(out, n.low64(), rationalPartSize);

  UInt<128> quotient;
  const uint64_t remainder = n.divmod64(static_cast<uint64_t>(rationalPartSize), &quotient);
  const std::string decimal = quotient.getDecimal();
  memcpy(out, decimal.data(), decimal.size());
  return formatFraction(out + decimal.size(), remainder, rationalPartSize);
}

std::string FormatMoney(int64_t n, int64_t rationalPartSize, bool fPlus)
{
  char buffer[MaxMoneySize];
  char *begin = buffer;
  if (fPlus && n >= 0)
    *begin++ = '+';
  return std::string(buffer, formatMoney(begin, n, rationalPartSize));
}

std::string FormatMoney(const UInt<128> &value, int64_t rationalPartSize)
{
  char buffer[MaxMoneySize];
  return std::string(buffer, formatMoney(buffer, value, rationalPartSize));
}

bool parseMoneyValue(const char *value, const int64_t rationalPartSize, int64_t *out)
{
  *out = 0;
  int64_t fractionalMultiplier = rationalPartSize;
  int64_t rationalPart = 0;
  int64_t fractionalPart = 0;
  const char *p = value;
  char s;

  // Parse rational part
  if (*p == 0)
    return false;
  for (;; p++) {
    s = *p;
    if (s >= '0' && s <= '9') {
      rationalPart *= 10;
      rationalPart += s - '0';
    } else if (s == '.') {
      break;
    } else if (s == '\0') {
      *out = rationalPart * rationalPartSize;
      return true;
    } else {
      return false;
    }
  }

  // Parse fractional part
  p++;
  for (;; p++) {
    s = *p;
    if (s >= '0' && s <= '9') {
      fractionalPart *= 10;
      fractionalPart += s - '0';
      fractionalMultiplier /= 10;
      if (fractionalMultiplier == 0)
        return false;
    } else if (s == '\0') {
      break;
    } else {
      return false;
    }
  }

  *out = rationalPart*rationalPartSize + fractionalPart*fractionalMultiplier;
  return true;
}
