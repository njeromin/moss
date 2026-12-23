/* Host test of the conversion between floating point and text which mlibc uses,
 against the host's C library. Needs glibc. Run from the repository root:
 c++ -std=gnu++20 -g -O2 -Wall -Wextra -Werror \
 -fsanitize=undefined -fsanitize-undefined-trap-on-error \
 -Iports/mlibc/sysdeps/include tests/libc/float_text_test.cpp \
 -o /tmp/float_text_test && /tmp/float_text_test
 */
#include <mlibc/float-text.hpp>

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <string>

namespace text = os::float_text;

static std::mt19937_64 rng{1};

template<typename T>
static std::string to_text(T value, char conversion, const text::Options &options) {
	std::string out;
	const text::Locale<char> locale = {".", "", ""};
	text::print(value, conversion, options, locale, [&](char c) { out += c; });
	return out;
}

[[noreturn]] static void fail(const char *what, const std::string &input,
		const std::string &actual, const std::string &expected) {
	printf("%s of %.200s: %.300s is not %.300s\n", what, input.c_str(), actual.c_str(), expected.c_str());
	exit(1);
}

template<typename T>
static T host_read(const char *string, char **end) {
	if constexpr (sizeof(T) == 4)
		return strtof(string, end);
	else if constexpr (sizeof(T) == 8)
		return strtod(string, end);
	else
		return strtof128(string, end);
}

template<typename T>
static std::string bytes(T value) {
	char out[40] = "";
	unsigned char data[sizeof(T)];
	memcpy(data, &value, sizeof(T));
	for (size_t i = 0; i < sizeof(T); i++)
		sprintf(out + 2 * i, "%02x", data[sizeof(T) - 1 - i]);
	return out;
}

template<typename T>
static void check_read(const std::string &string) {
	const char *end;
	bool out_of_range;
	T actual = text::read<T, char>(string.c_str(), ".", &end, &out_of_range);
	char *host_end;
	errno = 0;
	T expected = host_read<T>(string.c_str(), &host_end);
	if (actual != actual && expected != expected)
		actual = expected;
	if (memcmp(&actual, &expected, sizeof(T)))
		fail("read", string, bytes(actual), bytes(expected));
	if ((end ? end : string.c_str()) != host_end)
		fail("end", string, end ? end : "none", host_end);
	// Whether a number which rounds up to the smallest normal one underflows differs.
	T magnitude = expected < 0 ? -expected : expected;
	T normal = text::Binary<T>{.mantissa = text::uint128{1} << text::Binary<T>::fraction_bits,
			.exponent = text::Binary<T>::min_exponent}.to_float();
	if (out_of_range != (errno == ERANGE) && magnitude != normal)
		fail("range", string, out_of_range ? "yes" : "no", "the opposite");
}

template<typename T>
static T random_float() {
	typename text::Encoding<sizeof(T)>::Bits bits = rng();
	if constexpr (sizeof(T) == 16)
		bits = bits << 64 | rng();
	T value;
	memcpy(&value, &bits, sizeof(value));
	// Also numbers of an ordinary size, and with few digits.
	switch (rng() % 4) {
		case 0: return static_cast<T>(static_cast<int64_t>(rng()) >> (rng() % 64)) / static_cast<T>(1 << (rng() % 12));
		case 1: return static_cast<T>(static_cast<int>(rng() % 2000001) - 1000000) / 1000;
		default: return value;
	}
}

static std::string random_digits(size_t max) {
	std::string out;
	for (size_t i = rng() % (max + 1); i; i--)
		out += static_cast<char>('0' + (rng() % 3 ? rng() % 10 : 0));
	return out;
}

template<typename T>
static void test_read(int count) {
	for (const char *string : {"", "-", ".", "+.e1", "0x", "0x.", "0x.p1", "0xg", "0x1p", "1e", "1e+", "1.e5x", ".5", "5.",
			"-0", "-0x0p5", "inf", "-INFINITY", "infinit", "iNf", "nan", "NaN(abc_1)x", "nan(", "nan(-)", "1e999999999999999999999",
			"-1e-999999999999999999999", "0e999999999999999999999", "0x1p99999999999999999999", "0x1p-99999999999999999999",
			"2.2250738585072011e-308", "2.2250738585072014e-308", "1.7976931348623158e308", "1.7976931348623159e308",
			"4.9406564584124654e-324", "2.4703282292062327e-324", "2.4703282292062328e-324", "9007199254740993",
			"9007199254740993.00000000000000000000000000000000000000000001", "0x1.fffffffffffff8p1023", "0x1.fffffffffffff7ffp1023",
			"0x0.00000000000008p-1022", "0x0.000000000000080001p-1022", "0x1.00000000000000000000000000000000000000000001p0",
			"0x123456789abcdef123456789abcdef123456789abcdef.8", "0x.0000000000000000000000000000000000000001"})
		check_read<T>(string);
	check_read<T>("0." + std::string(20000, '0') + "1e20001");
	check_read<T>("1" + std::string(20000, '0') + "e-20000");
	check_read<T>("1." + std::string(20000, '0') + "1");
	for (int i = 0; i < count; i++) {
		std::string string = rng() % 2 ? "-" : "";
		string += random_digits(rng() % 8 ? 25 : 1500) + "." + random_digits(rng() % 8 ? 25 : 1500);
		if (rng() % 3) {
			int range = text::Encoding<sizeof(T)>::max_exponent * 2 / 5;
			string += "e" + std::to_string(static_cast<int>(rng() % (2 * range)) - range);
		}
		check_read<T>(string);
		// Exactly between two numbers, and next to that.
		auto value = text::Binary<T>::from(random_float<T>());
		if (value.nan || value.infinite || !value.mantissa)
			continue;
		if (sizeof(T) == 16 && i % 50)
			continue;
		text::Decimal<T> middle;
		middle.set(value.mantissa * 2 + 1, value.exponent - 1);
		std::string digits;
		int lowest = middle.lowest();
		for (int position = middle.highest(); position >= lowest; position--)
			digits += static_cast<char>('0' + middle.digit(position));
		std::string exponent = "e" + std::to_string(lowest);
		check_read<T>(digits + exponent);
		check_read<T>(digits + ".0000000000001" + exponent);
		digits.back()--;
		check_read<T>(digits + ".9999" + exponent);
	}
}

template<typename T>
static void test_print(int count) {
	for (int i = 0; i < count; i++) {
		T value = random_float<T>();
		char conversion = "eEfFgGaA"[rng() % 8];
		text::Options options;
		options.precision = static_cast<int>(rng() % 24) - 1;
		if (rng() % 200 == 0)
			options.precision = static_cast<int>(rng() % 1500);
		char actual[60000];
		char format[40];
		std::string flags = "%";
		if constexpr (sizeof(T) == 8) {
			options.left_justify = rng() % 4 == 0;
			options.always_sign = rng() % 4 == 0;
			options.space_sign = rng() % 4 == 0;
			// Glibc loses a zero in "%#.2g" of 99.97.
			options.alternative = conversion != 'g' && conversion != 'G' && rng() % 4 == 0;
			options.fill_zeros = !options.left_justify && rng() % 4 == 0;
			options.width = rng() % 2 ? rng() % 40 : 0;
			flags += options.left_justify ? "-" : "";
			flags += options.always_sign ? "+" : "";
			flags += options.space_sign ? " " : "";
			flags += options.alternative ? "#" : "";
			flags += options.fill_zeros ? "0" : "";
			flags += options.width ? std::to_string(options.width) : "";
		}
		if (options.precision >= 0)
			flags += "." + std::to_string(options.precision);
		snprintf(format, sizeof(format), "%s%c", flags.c_str(), conversion);
		if constexpr (sizeof(T) == 8) {
			snprintf(actual, sizeof(actual), format, value);
		} else {
			strfromf128(actual, sizeof(actual), format, value);
		}
		auto parts = text::Binary<T>::from(value);
		if ((conversion == 'a' || conversion == 'A') && !(parts.mantissa >> text::Binary<T>::fraction_bits))
			continue; // The host starts these with a zero.
		std::string printed = to_text(value, conversion, options);
		if (printed != actual)
			fail(format, bytes(value), printed, actual);
	}
}

static void test_alternative() {
	auto check = [](double value, int precision, const char *expected) {
		std::string actual = to_text(value, 'g', {.precision = precision, .alternative = true});
		if (actual != expected)
			fail("%#g", expected, actual, expected);
	};
	check(99.97, 2, "1.0e+02");
	check(50, 2, "50.");
	check(999.96, 3, "1.00e+03");
	check(100000, -1, "100000.");
	check(0.0001, 3, "0.000100");
	check(0, 3, "0.00");
}

static void test_groups() {
	auto grouped = [](double value, const char *grouping, text::Options options) {
		std::string out;
		const text::Locale<char> locale = {",", "..", grouping};
		options.group = true;
		text::print(value, 'f', options, locale, [&](char c) { out += c; });
		return out;
	};
	auto check = [](const std::string &actual, const std::string &expected) {
		if (actual != expected)
			fail("groups", "", actual, expected);
	};
	check(grouped(1234567.5, "\3", {.precision = 1}), "1..234..567,5");
	check(grouped(123456, "\3", {.width = 10, .precision = 0}), "  123..456");
	check(grouped(999.9, "\3", {.precision = 0}), "1..000");
	check(grouped(123456789, "\2\3", {.precision = 0}), "1..234..567..89");
	check(grouped(123456789, "\3\177", {.precision = 0}), "123456..789");
	check(grouped(123, "\3", {.precision = 0}), "123");
	check(grouped(1234, "", {.precision = 0}), "1234");
}

int main() {
	test_read<float>(300000);
	test_read<double>(300000);
	test_read<_Float128>(20000);
	test_print<double>(1000000);
	test_print<_Float128>(20000);
	test_alternative();
	test_groups();
	puts("float_text_test passed");
}
