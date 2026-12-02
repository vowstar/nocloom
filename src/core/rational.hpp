#pragma once
#include <nocloom/traffic.hpp>
#include <numeric>

// Checked arithmetic on Rational (traffic.hpp): every result is in lowest terms, and a numerator
// or denominator beyond 128 bits throws RationalRange.
namespace nocloom::detail {
struct RationalRange {};
using Wide = RationalWord;
inline Wide wide_gcd(Wide a, Wide b) {
  while (b != 0) {
    const Wide rest = a % b;
    a = b;
    b = rest;
  }
  return a;
}
inline Wide wide_mul(Wide a, Wide b) {
  Wide out = 0;
  if (__builtin_mul_overflow(a, b, &out))
    throw RationalRange{};
  return out;
}
inline Wide wide_add(Wide a, Wide b) {
  Wide out = 0;
  if (__builtin_add_overflow(a, b, &out))
    throw RationalRange{};
  return out;
}
inline Rational ratio(Wide numerator, Wide denominator = 1) {
  if (denominator == 0)
    throw RationalRange{};
  const Wide divisor = wide_gcd(numerator, denominator);
  return {numerator / divisor, denominator / divisor};
}
inline Rational operator+(const Rational &a, const Rational &b) {
  const Wide divisor = wide_gcd(a.denominator, b.denominator);
  const Wide scale = b.denominator / divisor;
  return ratio(
      wide_add(wide_mul(a.numerator, scale), wide_mul(b.numerator, a.denominator / divisor)),
      wide_mul(a.denominator, scale));
}
inline Rational operator*(const Rational &a, const Rational &b) {
  const Wide left = wide_gcd(a.numerator, b.denominator),
             right = wide_gcd(b.numerator, a.denominator);
  return ratio(wide_mul(a.numerator / left, b.numerator / right),
               wide_mul(a.denominator / right, b.denominator / left));
}
inline Rational operator/(const Rational &a, const Rational &b) {
  if (b.numerator == 0)
    throw RationalRange{};
  return a * Rational{b.denominator, b.numerator};
}
inline Rational &operator+=(Rational &a, const Rational &b) { return a = a + b; }
inline bool less(const Rational &a, const Rational &b) {
  return wide_mul(a.numerator, b.denominator) < wide_mul(b.numerator, a.denominator);
}
// a - b for a at or above b.
inline Rational difference(const Rational &a, const Rational &b) {
  const Wide divisor = wide_gcd(a.denominator, b.denominator);
  const Wide scale = b.denominator / divisor;
  const Wide left = wide_mul(a.numerator, scale),
             right = wide_mul(b.numerator, a.denominator / divisor);
  if (left < right)
    throw RationalRange{};
  return ratio(left - right, wide_mul(a.denominator, scale));
}
} // namespace nocloom::detail
