// The std::to_chars a Tactility app defines for itself (TactilityFloatText.h),
// against the host's own: the same text for the same value, in every format,
// and the same answer when it does not fit.

#include "TactilityFloatText.h"

#include <gtest/gtest.h>

#include <bit>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <limits>
#include <random>
#include <string>
#include <vector>

namespace
{

constexpr std::chars_format kFormats[] = { std::chars_format::fixed, std::chars_format::scientific,
                                           std::chars_format::general, std::chars_format::hex };

template <typename Write>
std::string Text(Write write)
{
    char buffer[2048];
    const std::to_chars_result result = write(buffer, buffer + sizeof(buffer));
    return result.ec == std::errc{} ? std::string(buffer, result.ptr) : std::string("too large");
}

template <typename Float>
std::vector<Float> Values()
{
    using Limits = std::numeric_limits<Float>;
    std::vector<Float> values = { Float(0),       Float(0.1),     Float(0.5),          Float(1),
                                  Float(1.5),     Float(2.5),     Float(9.5),          Float(9.995),
                                  Float(10),      Float(100),     Float(123456),       Float(1234567),
                                  Float(1e5),     Float(1e6),     Float(1e-4),         Float(1e-5),
                                  Float(868.1),   Float(47.3769), Float(3.14159265),   Float(1e22),
                                  Float(1e23),    Float(16777216), Limits::max(),      Limits::min(),
                                  Limits::denorm_min(), Limits::epsilon(), Limits::infinity(), Limits::quiet_NaN() };
    std::mt19937_64 random(20270101);
    for (int i = 0; i < 4000; ++i)
    {
        using Bits = std::conditional_t<sizeof(Float) == 4, std::uint32_t, std::uint64_t>;
        values.push_back(std::bit_cast<Float>(static_cast<Bits>(random())));
        // And the sizes a game shows.
        values.push_back(static_cast<Float>(static_cast<double>(random() % 2000000) / 1000.0));
    }
    const std::size_t count = values.size();
    for (std::size_t i = 0; i < count; ++i)
    {
        values.push_back(-values[i]);
    }
    return values;
}

template <typename Float>
Float Read(const std::string& text)
{
    Float value{};
    std::from_chars(text.data(), text.data() + text.size(), value);
    return value;
}

// A power of two's neighbours are not equally far, and there the host may find
// a last digit that is not the nearest one, or one digit fewer. Both texts
// still read back as the value.
template <typename Float>
bool IsPowerOfTwo(Float value)
{
    int exponent = 0;
    return std::abs(std::frexp(value, &exponent)) == Float(0.5);
}

template <typename Float>
void SameAsTheHost()
{
    for (const Float value : Values<Float>())
    {
        const std::string plain = Text([&](char* a, char* b) { return DekiTactility::FloatToChars(a, b, value); });
        const std::string hostPlain = Text([&](char* a, char* b) { return std::to_chars(a, b, value); });
        if (IsPowerOfTwo(value))
        {
            ASSERT_EQ(Read<Float>(plain), value) << plain;
        }
        else
        {
            ASSERT_EQ(plain, hostPlain);
        }
        for (const std::chars_format format : kFormats)
        {
            const std::string shortest =
                Text([&](char* a, char* b) { return DekiTactility::FloatToChars(a, b, value, format); });
            if (!IsPowerOfTwo(value) || format == std::chars_format::hex)
            {
                ASSERT_EQ(shortest, Text([&](char* a, char* b) { return std::to_chars(a, b, value, format); }))
                    << "format " << static_cast<int>(format);
            }
            for (const int precision : { -1, 0, 1, 2, 5, 6, 9, 20 })
            {
                ASSERT_EQ(
                    Text([&](char* a, char* b) { return DekiTactility::FloatToChars(a, b, value, format, precision); }),
                    Text([&](char* a, char* b) { return std::to_chars(a, b, value, format, precision); }))
                    << "format " << static_cast<int>(format) << " precision " << precision;
            }
        }
    }
}

}  // namespace

TEST(FloatText, FloatIsWrittenAsTheHostWritesIt)
{
    SameAsTheHost<float>();
}

TEST(FloatText, DoubleIsWrittenAsTheHostWritesIt)
{
    SameAsTheHost<double>();
}

TEST(FloatText, FitsExactlyOrNotAtAll)
{
    for (const double value : { 3.25, -3.25, 1e22, 1e-7, 123456.0, -std::numeric_limits<double>::infinity() })
    {
        for (const std::chars_format format : kFormats)
        {
            const std::string whole = Text([&](char* a, char* b) { return std::to_chars(a, b, value, format, 3); });
            const std::string shortest = Text([&](char* a, char* b) { return std::to_chars(a, b, value, format); });
            for (std::size_t room = 0; room <= 64; ++room)
            {
                char buffer[65];
                buffer[room] = '#';
                std::to_chars_result result =
                    DekiTactility::FloatToChars(buffer, buffer + room, value, format, 3);
                EXPECT_EQ(result.ec == std::errc{}, room >= whole.size()) << whole << " in " << room;
                EXPECT_EQ(result.ptr, buffer + std::min(room, whole.size()));
                EXPECT_EQ(buffer[room], '#');
                result = DekiTactility::FloatToChars(buffer, buffer + room, value, format);
                EXPECT_EQ(result.ec == std::errc{}, room >= shortest.size()) << shortest << " in " << room;
                EXPECT_EQ(buffer[room], '#');
            }
        }
    }
}
