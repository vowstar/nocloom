// The text forms of an exact fraction (traffic.hpp).
#include "rational.hpp"
#include <algorithm>
#include <string>

namespace nocloom {
namespace {
std::string digits_of(RationalWord value) {
  std::string out;
  do {
    out.insert(out.begin(), static_cast<char>('0' + static_cast<int>(value % 10)));
    value /= 10;
  } while (value != 0);
  return out;
}
// The next decimal digit of rest / divisor for rest below divisor: ten additions, each reduced
// modulo the divisor, so that no step leaves 128 bits.
int next_digit(RationalWord &rest, RationalWord divisor) {
  const RationalWord step = rest;
  RationalWord sum = 0;
  int digit = 0;
  for (int i = 0; i < 10; ++i) {
    const RationalWord next = sum + step;
    if (next < sum || next >= divisor) {
      sum = next - divisor;
      ++digit;
    } else {
      sum = next;
    }
  }
  rest = sum;
  return digit;
}
} // namespace

std::string fraction_text(const Rational &value) {
  const auto lowest = detail::ratio(value.numerator, value.denominator);
  return lowest.denominator == 1
             ? digits_of(lowest.numerator)
             : digits_of(lowest.numerator) + "/" + digits_of(lowest.denominator);
}

std::string decimal_text(const Rational &value) {
  constexpr std::size_t kept = 9;
  if (value.denominator == 0)
    throw detail::RationalRange{};
  if (value.numerator == 0)
    return "0";
  const RationalWord whole = value.numerator / value.denominator;
  RationalWord rest = value.numerator % value.denominator;
  // The significant digits with one guard digit, the count of whole digits, and the zeros between
  // the point and the first digit of a value below one.
  std::string digits = whole == 0 ? std::string{} : digits_of(whole);
  std::size_t whole_digits = digits.size(), zeros = 0;
  bool leading = whole == 0;
  while (digits.size() < kept + 1) {
    const int digit = next_digit(rest, value.denominator);
    if (leading && digit == 0) {
      ++zeros;
      continue;
    }
    leading = false;
    digits.push_back(static_cast<char>('0' + digit));
  }
  const bool up = digits[kept] >= '5';
  digits.resize(kept);
  if (up) {
    std::size_t at = kept;
    while (at > 0 && digits[at - 1] == '9')
      digits[--at] = '0';
    if (at > 0) {
      ++digits[at - 1];
    } else {
      digits.front() = '1';
      if (whole_digits > 0 || zeros == 0)
        ++whole_digits;
      else
        --zeros;
    }
  }
  if (whole_digits >= kept)
    return digits + std::string(whole_digits - kept, '0');
  auto fraction = std::string(zeros, '0') + digits.substr(whole_digits);
  fraction.erase(
      std::find_if(fraction.rbegin(), fraction.rend(), [](char c) { return c != '0'; }).base(),
      fraction.end());
  const auto head = whole_digits == 0 ? std::string{"0"} : digits.substr(0, whole_digits);
  return fraction.empty() ? head : head + "." + fraction;
}
} // namespace nocloom
