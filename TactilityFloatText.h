#pragma once

// std::to_chars for float and double, for Tactility, whose firmware exports
// libstdc++'s whole-number std::to_chars to apps but not these. std::format
// writes every float with them. TactilityLibcxx.cpp defines them with this.
//
// The digits come from snprintf and strtod, which Tactility does export. They
// are the ones libstdc++ writes: with a precision, what printf writes in the
// "C" locale; without one, the fewest digits that read back as the same value.

#include <bit>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <system_error>
#include <type_traits>

namespace DekiTactility
{

namespace FloatText
{

inline std::to_chars_result TooLarge(char* last)
{
    return { last, std::errc::value_too_large };
}

inline std::to_chars_result Copy(char* first, char* last, const char* text, std::size_t length)
{
    if (static_cast<std::size_t>(last - first) < length)
    {
        return TooLarge(last);
    }
    std::memcpy(first, text, length);
    return { first + length, std::errc{} };
}

// What snprintf writes, without its closing zero: a text that fills
// [first, last) to the last character fits, which snprintf alone refuses.
inline std::to_chars_result Print(char* first, char* last, char conversion, int precision, double value)
{
    const char format[] = { '%', '.', '*', conversion, '\0' };
    const std::size_t room = static_cast<std::size_t>(last - first);
    const int written = std::snprintf(first, room, format, precision, value);
    if (written < 0 || static_cast<std::size_t>(written) > room)
    {
        return TooLarge(last);
    }
    const std::size_t length = static_cast<std::size_t>(written);
    if (length < room)
    {
        return { first + length, std::errc{} };
    }
    char* const whole = static_cast<char*>(std::malloc(length + 1));
    if (!whole)
    {
        return TooLarge(last);
    }
    std::snprintf(whole, length + 1, format, precision, value);
    std::memcpy(first, whole, length);
    std::free(whole);
    return { last, std::errc{} };
}

// Whether `text` reads back as `value`. Tactility exports strtod but not
// strtof, so a float is checked against the halfway points to its neighbours,
// which a double holds exactly. A text right at one reads back as the
// neighbour whose last bit is 0.
template <typename Float>
bool ReadsBackAs(const char* text, Float value)
{
    const double read = std::strtod(text, nullptr);
    if constexpr (std::is_same_v<Float, float>)
    {
        const std::uint32_t bits = std::bit_cast<std::uint32_t>(value);
        const double exact = value;
        const double below = bits == 0 ? -exact : static_cast<double>(std::bit_cast<float>(bits - 1));
        const float next = std::bit_cast<float>(bits + 1);
        const double above = next > std::numeric_limits<float>::max() ? exact + (exact - below) : static_cast<double>(next);
        const double low = (below + exact) / 2;
        const double high = (exact + above) / 2;
        return (read > low && read < high) || ((bits & 1) == 0 && (read == low || read == high));
    }
    else
    {
        return read == value;
    }
}

// A positive value's fewest digits, and the power of ten of the first one.
struct Digits
{
    char digit[std::numeric_limits<double>::max_digits10 + 1];
    int count;
    int exponent;
};

template <typename Float>
Digits ShortestDigits(Float value)
{
    constexpr int kMost = std::numeric_limits<Float>::max_digits10;
    // d.ddde-ddd
    char text[kMost + 8];
    for (int count = 1;; ++count)
    {
        std::snprintf(text, sizeof(text), "%.*e", count - 1, static_cast<double>(value));
        if (count == kMost || ReadsBackAs(text, value))
        {
            break;
        }
    }

    Digits digits{};
    const char* at = text;
    for (; *at != 'e'; ++at)
    {
        if (*at != '.')
        {
            digits.digit[digits.count++] = *at;
        }
    }
    while (digits.count > 1 && digits.digit[digits.count - 1] == '0')
    {
        --digits.count;
    }
    digits.exponent = std::atoi(at + 1);
    return digits;
}

inline std::to_chars_result Scientific(char* first, char* last, const Digits& digits)
{
    char text[sizeof(Digits::digit) + 8];
    std::size_t length = 0;
    text[length++] = digits.digit[0];
    if (digits.count > 1)
    {
        text[length++] = '.';
        std::memcpy(text + length, digits.digit + 1, static_cast<std::size_t>(digits.count - 1));
        length += static_cast<std::size_t>(digits.count - 1);
    }
    length += static_cast<std::size_t>(std::snprintf(text + length, sizeof(text) - length, "e%+03d", digits.exponent));
    return Copy(first, last, text, length);
}

inline std::to_chars_result Fixed(char* first, char* last, const Digits& digits, double value)
{
    // A whole number wider than its shortest digits is written in full, not
    // with zeros in place of the digits left out.
    if (digits.exponent >= digits.count)
    {
        return Print(first, last, 'f', 0, value);
    }
    const int whole = digits.exponent + 1;
    const std::size_t count = static_cast<std::size_t>(digits.count);
    const std::size_t zeros = whole > 0 ? 0 : static_cast<std::size_t>(-whole);
    const std::size_t length = whole > 0 ? count + (digits.count > whole ? 1 : 0) : 2 + zeros + count;
    if (static_cast<std::size_t>(last - first) < length)
    {
        return TooLarge(last);
    }
    if (whole <= 0)
    {
        *first++ = '0';
        *first++ = '.';
        std::memset(first, '0', zeros);
        std::memcpy(first + zeros, digits.digit, count);
        return { first + zeros + count, std::errc{} };
    }
    const std::size_t before = static_cast<std::size_t>(whole);
    std::memcpy(first, digits.digit, before);
    first += before;
    if (count > before)
    {
        *first++ = '.';
        std::memcpy(first, digits.digit + before, count - before);
        first += count - before;
    }
    return { first, std::errc{} };
}

// Hexadecimal, without printf's "0x": as few digits as hold the value exactly,
// or `precision` of them, rounded to even.
template <typename Float>
std::to_chars_result Hex(char* first, char* last, Float value, int precision)
{
    using Bits = std::conditional_t<std::is_same_v<Float, float>, std::uint32_t, std::uint64_t>;
    constexpr int kStored = std::numeric_limits<Float>::digits - 1;
    // The fraction in whole hex digits: a float's 23 bits take 24.
    constexpr int kDigits = (kStored + 3) / 4;
    constexpr int kPad = kDigits * 4 - kStored;
    constexpr int kBias = std::numeric_limits<Float>::max_exponent - 1;

    const Bits bits = std::bit_cast<Bits>(value);
    Bits mantissa = static_cast<Bits>((bits & ((Bits{ 1 } << kStored) - 1)) << kPad);
    int exponent = static_cast<int>(bits >> kStored) - kBias;
    if (exponent == -kBias)
    {
        // A tiny value with no leading one. Written exactly, its first one is
        // brought up to that place, as libstdc++ does.
        exponent = mantissa == 0 ? 0 : exponent + 1;
        while (precision < 0 && mantissa != 0 && (mantissa >> (kDigits * 4)) == 0)
        {
            mantissa <<= 1;
            --exponent;
        }
    }
    else
    {
        mantissa |= Bits{ 1 } << (kDigits * 4);
    }

    int shown = kDigits;
    if (precision < 0)
    {
        while (shown > 0 && ((mantissa >> ((kDigits - shown) * 4)) & 0xF) == 0)
        {
            --shown;
        }
    }
    else if (precision < kDigits)
    {
        shown = precision;
        const int dropped = (kDigits - shown) * 4;
        const Bits half = Bits{ 1 } << (dropped - 1);
        const Bits rest = mantissa & ((Bits{ 1 } << dropped) - 1);
        mantissa >>= dropped;
        if (rest > half || (rest == half && (mantissa & 1) != 0))
        {
            ++mantissa;
        }
        mantissa <<= dropped;
    }

    char tail[8];
    const std::size_t tailLength = static_cast<std::size_t>(std::snprintf(tail, sizeof(tail), "p%+d", exponent));
    const std::size_t zeros = precision > kDigits ? static_cast<std::size_t>(precision - kDigits) : 0;
    const std::size_t digits = static_cast<std::size_t>(shown);
    const std::size_t length = 1 + (digits + zeros > 0 ? 1 : 0) + digits + zeros + tailLength;
    if (static_cast<std::size_t>(last - first) < length)
    {
        return TooLarge(last);
    }
    *first++ = static_cast<char>('0' + static_cast<int>(mantissa >> (kDigits * 4)));
    if (digits + zeros > 0)
    {
        *first++ = '.';
    }
    for (int i = 1; i <= shown; ++i)
    {
        *first++ = "0123456789abcdef"[(mantissa >> ((kDigits - i) * 4)) & 0xF];
    }
    std::memset(first, '0', zeros);
    first += zeros;
    std::memcpy(first, tail, tailLength);
    return { first + tailLength, std::errc{} };
}

// Writes the sign, and the whole text of a value that is not a number.
// Returns whether that was all of it; `value` is positive afterwards.
template <typename Float>
bool SignAndSpecial(char*& first, char* last, Float& value, std::to_chars_result& result)
{
    using Bits = std::conditional_t<std::is_same_v<Float, float>, std::uint32_t, std::uint64_t>;
    constexpr Bits kSign = Bits{ 1 } << (sizeof(Bits) * 8 - 1);
    const Bits bits = std::bit_cast<Bits>(value);
    if ((bits & kSign) != 0)
    {
        if (first == last)
        {
            result = TooLarge(last);
            return true;
        }
        *first++ = '-';
        value = std::bit_cast<Float>(static_cast<Bits>(bits & ~kSign));
    }
    const Bits infinity = std::bit_cast<Bits>(std::numeric_limits<Float>::infinity());
    if ((bits & ~kSign) >= infinity)
    {
        result = Copy(first, last, (bits & ~kSign) == infinity ? "inf" : "nan", 3);
        return true;
    }
    return false;
}

}  // namespace FloatText

// std::to_chars(first, last, value, format).
template <typename Float>
std::to_chars_result FloatToChars(char* first, char* last, Float value, std::chars_format format)
{
    std::to_chars_result result{};
    if (FloatText::SignAndSpecial(first, last, value, result))
    {
        return result;
    }
    if (format == std::chars_format::hex)
    {
        return FloatText::Hex(first, last, value, -1);
    }
    const FloatText::Digits digits = FloatText::ShortestDigits(value);
    const bool fixed = format == std::chars_format::fixed ||
                       (format == std::chars_format::general && digits.exponent >= -4 && digits.exponent < 6);
    return fixed ? FloatText::Fixed(first, last, digits, static_cast<double>(value))
                 : FloatText::Scientific(first, last, digits);
}

// std::to_chars(first, last, value): fixed or scientific, the shorter of the
// two, and fixed when they are as long.
template <typename Float>
std::to_chars_result FloatToChars(char* first, char* last, Float value)
{
    std::to_chars_result result{};
    if (FloatText::SignAndSpecial(first, last, value, result))
    {
        return result;
    }
    const FloatText::Digits digits = FloatText::ShortestDigits(value);
    const int whole = digits.exponent + 1;
    const int exponentDigits = digits.exponent > 99 || digits.exponent < -99 ? 3 : 2;
    const int scientific = digits.count + (digits.count > 1 ? 1 : 0) + 2 + exponentDigits;
    const int fixed = whole <= 0 ? 2 - whole + digits.count : (digits.count > whole ? digits.count + 1 : whole);
    return fixed <= scientific ? FloatText::Fixed(first, last, digits, static_cast<double>(value))
                               : FloatText::Scientific(first, last, digits);
}

// std::to_chars(first, last, value, format, precision).
template <typename Float>
std::to_chars_result FloatToChars(char* first, char* last, Float value, std::chars_format format, int precision)
{
    std::to_chars_result result{};
    if (FloatText::SignAndSpecial(first, last, value, result))
    {
        return result;
    }
    if (format == std::chars_format::hex)
    {
        return FloatText::Hex(first, last, value, precision);
    }
    const char conversion = format == std::chars_format::fixed        ? 'f'
                            : format == std::chars_format::scientific ? 'e'
                                                                      : 'g';
    return FloatText::Print(first, last, conversion, precision < 0 ? 6 : precision, static_cast<double>(value));
}

}  // namespace DekiTactility
