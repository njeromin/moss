#pragma once

// Exact conversion between floating point and text, for printf and strtod. What mlibc
// has instead loses digits, and cannot print numbers above 2^64. Both directions round to
// the nearest, and to even if two are as near. tests/libc/float_text_test.cpp compares
// this with the C library of the host.

#include <stddef.h>
#include <stdint.h>

namespace os::float_text {

using uint128 = unsigned __int128;

template<int size>
struct Encoding;

template<>
struct Encoding<4> {
	using Bits = uint32_t;
	static constexpr int mantissa_bits = 24;
	static constexpr int max_exponent = 128;
	// Any further digits only matter by not all being zero.
	static constexpr int max_digits = 120;
};

template<>
struct Encoding<8> {
	using Bits = uint64_t;
	static constexpr int mantissa_bits = 53;
	static constexpr int max_exponent = 1024;
	static constexpr int max_digits = 780;
};

template<>
struct Encoding<16> {
	using Bits = uint128;
	static constexpr int mantissa_bits = 113;
	static constexpr int max_exponent = 16384;
	static constexpr int max_digits = 11600;
};

inline int bit_length(uint128 value) {
	auto high = static_cast<uint64_t>(value >> 64);
	auto low = static_cast<uint64_t>(value);
	return high ? 128 - __builtin_clzll(high) : low ? 64 - __builtin_clzll(low) : 0;
}

// A number as mantissa * 2^exponent.
template<typename T>
struct Binary {
	using E = Encoding<sizeof(T)>;
	using Bits = typename E::Bits;
	static constexpr int fraction_bits = E::mantissa_bits - 1;
	static constexpr int exponent_mask = 2 * E::max_exponent - 1;
	static constexpr int min_exponent = 3 - E::max_exponent - E::mantissa_bits;

	bool negative = false;
	bool infinite = false;
	bool nan = false;
	uint128 mantissa = 0;
	int exponent = 0;

	static Binary from(T value) {
		Bits bits;
		__builtin_memcpy(&bits, &value, sizeof(bits));
		Binary result;
		result.negative = bits >> (sizeof(T) * 8 - 1);
		int biased = static_cast<int>(bits >> fraction_bits) & exponent_mask;
		result.mantissa = bits & ((Bits{1} << fraction_bits) - 1);
		if (biased == exponent_mask) {
			result.nan = result.mantissa != 0;
			result.infinite = !result.nan;
		} else if (biased) {
			result.mantissa |= Bits{1} << fraction_bits;
			result.exponent = min_exponent + biased - 1;
		} else {
			result.exponent = min_exponent;
		}
		return result;
	}

	// The mantissa must have all of its bits, unless the exponent is the lowest.
	T to_float() const {
		Bits bits;
		if (infinite || nan) {
			bits = Bits{exponent_mask} << fraction_bits;
			if (nan)
				bits |= Bits{1} << (fraction_bits - 1);
		} else {
			bits = static_cast<Bits>(mantissa);
			// Adds to the topmost bit of the mantissa, which is not stored.
			if (mantissa >> fraction_bits)
				bits += static_cast<Bits>(exponent - min_exponent) << fraction_bits;
		}
		if (negative)
			bits |= Bits{1} << (sizeof(T) * 8 - 1);
		T value;
		__builtin_memcpy(&value, &bits, sizeof(value));
		return value;
	}

	// Add one if what was cut off is above half, or is half and this is odd.
	void round(int compared_with_half, bool inexact, bool *out_of_range) {
		if (compared_with_half > 0 || (compared_with_half == 0 && (mantissa & 1)))
			mantissa++;
		if (mantissa >> E::mantissa_bits) {
			mantissa >>= 1;
			exponent++;
		}
		if (exponent + E::mantissa_bits > E::max_exponent) {
			infinite = true;
			*out_of_range = true;
		} else if (inexact && !(mantissa >> fraction_bits)) {
			*out_of_range = true;
		}
	}
};

inline constexpr uint32_t powers_of_ten[] = {
	1, 10, 100, 1000, 10000, 100000, 1000000, 10000000, 100000000, 1000000000,
};

// A number with all of its decimal digits, nine to a word. Digits have the power of ten
// which they stand for as their position.
template<typename T>
struct Decimal {
	using E = Encoding<sizeof(T)>;
	static constexpr uint32_t base = 1000000000;
	// Reading divides the largest numbers by about 2^max_exponent, and each time adds a
	// digit to those which were read.
	static constexpr int integer_words = E::max_exponent * 31 / 100 / 9 + 8;
	static constexpr int fraction_words = (E::max_digits + E::max_exponent * 135 / 100 + 200) / 9;

	// Words outside of first and end are zero.
	uint32_t words[integer_words + fraction_words] = {};
	int first = integer_words;
	int end = integer_words;

	bool is_zero() const { return first == end; }

	void trim() {
		while (first < end && !words[first])
			first++;
		while (first < end && !words[end - 1])
			end--;
		if (first == end)
			first = end = integer_words;
	}

	// By 2^shift, up to 29.
	void multiply(int shift) {
		uint64_t carry = 0;
		for (int i = end - 1; i >= first; i--) {
			uint64_t value = (uint64_t{words[i]} << shift) + carry;
			words[i] = value % base;
			carry = value / base;
		}
		if (carry)
			words[--first] = carry;
		trim();
	}

	// By 2^shift, up to 9.
	void divide(int shift) {
		uint32_t rest = 0;
		for (int i = first; i < end; i++) {
			uint32_t value = words[i];
			words[i] = (value >> shift) + rest * (base >> shift);
			rest = value & ((1u << shift) - 1);
		}
		if (rest)
			words[end++] = rest * (base >> shift);
		trim();
	}

	void set(uint128 mantissa, int exponent) {
		while (mantissa) {
			words[--first] = static_cast<uint32_t>(mantissa % base);
			mantissa /= base;
		}
		trim();
		for (int step; exponent > 0; exponent -= step) {
			step = exponent < 29 ? exponent : 29;
			multiply(step);
		}
		for (int step; exponent < 0; exponent += step) {
			step = exponent > -9 ? -exponent : 9;
			divide(step);
		}
	}

	static int word_of(int position) {
		// Rounds down.
		int group = position >= 0 ? position / 9 : -((8 - position) / 9);
		return integer_words - 1 - group;
	}

	static uint32_t unit_of(int position) {
		return powers_of_ten[((position % 9) + 9) % 9];
	}

	int digit(int position) const {
		int i = word_of(position);
		return i < first || i >= end ? 0 : words[i] / unit_of(position) % 10;
	}

	void add_digit(int position, int digit) {
		int i = word_of(position);
		words[i] += digit * unit_of(position);
		if (is_zero()) {
			first = i;
			end = i + 1;
		}
		if (i >= end)
			end = i + 1;
	}

	// The positions of the first and last digits which are not zero.
	int highest() const {
		if (is_zero())
			return 0;
		int position = 9 * (integer_words - 1 - first);
		for (uint32_t value = words[first]; value >= 10; value /= 10)
			position++;
		return position;
	}

	int lowest() const {
		if (is_zero())
			return 0;
		int position = 9 * (integer_words - end);
		for (uint32_t value = words[end - 1]; value % 10 == 0; value /= 10)
			position++;
		return position;
	}

	// How what follows a word compares with half a unit of that word.
	int compare_rest(int word) const {
		if (word + 1 >= end)
			return -1;
		uint32_t next = word + 1 < first ? 0 : words[word + 1];
		if (next != base / 2)
			return next < base / 2 ? -1 : 1;
		return word + 2 < end ? 1 : 0;
	}

	// Keep the digits down to this position.
	void round_to(int position) {
		if (is_zero())
			return;
		if (position > highest() + 1) {
			for (int i = first; i < end; i++)
				words[i] = 0;
			trim();
			return;
		}
		int i = word_of(position);
		if (i >= end)
			return;
		uint32_t unit = unit_of(position);
		uint32_t rest = words[i] % unit;
		int compared;
		if (unit == 1)
			compared = compare_rest(i);
		else if (rest != unit / 2)
			compared = rest < unit / 2 ? -1 : 1;
		else
			compared = i + 1 < end ? 1 : 0;
		bool up = compared > 0 || (compared == 0 && (words[i] / unit) % 2);
		for (int j = i + 1; j < end; j++)
			words[j] = 0;
		if (i < first)
			first = i;
		end = i + 1;
		words[i] -= rest;
		if (up) {
			words[i] += unit;
			for (; words[i] >= base; i--) {
				words[i] -= base;
				words[i - 1]++;
				if (i - 1 < first)
					first = i - 1;
			}
		}
		trim();
	}

	Binary<T> to_binary(bool *out_of_range) {
		using B = Binary<T>;
		B result;
		while (first < integer_words - 4) {
			divide(9);
			result.exponent += 9;
		}
		for (;;) {
			result.mantissa = 0;
			for (int i = integer_words - 4; i < integer_words; i++)
				result.mantissa = result.mantissa * base + words[i];
			int bits = bit_length(result.mantissa);
			int step;
			if (bits > E::mantissa_bits) {
				step = bits - E::mantissa_bits;
				if (step > 9)
					step = 9;
				divide(step);
				result.exponent += step;
			} else if (bits < E::mantissa_bits && result.exponent > B::min_exponent) {
				step = bits ? E::mantissa_bits - bits : 29;
				if (step > 29)
					step = 29;
				if (step > result.exponent - B::min_exponent)
					step = result.exponent - B::min_exponent;
				multiply(step);
				result.exponent -= step;
			} else {
				break;
			}
		}
		result.round(compare_rest(integer_words - 1), end > integer_words, out_of_range);
		return result;
	}
};

// Reading

template<typename Char>
int hex_digit(Char c) {
	if (c >= '0' && c <= '9')
		return c - '0';
	if (c >= 'a' && c <= 'f')
		return c - 'a' + 10;
	if (c >= 'A' && c <= 'F')
		return c - 'A' + 10;
	return 16;
}

// Whether the string starts with a word, which is in lower case.
template<typename Char>
bool starts_with(const Char *string, const char *word) {
	for (; *word; string++, word++) {
		if (*string != *word && *string != *word - 'a' + 'A')
			return false;
	}
	return true;
}

// Read a number without spaces before it. The end is NULL if there is none.
template<typename T, typename Char>
T read(const Char *string, const Char *point, const Char **number_end, bool *out_of_range) {
	using E = Encoding<sizeof(T)>;
	using B = Binary<T>;
	B result;
	*out_of_range = false;
	*number_end = nullptr;
	if (*string == '+' || *string == '-')
		result.negative = *string++ == '-';

	if (starts_with(string, "inf")) {
		result.infinite = true;
		*number_end = string + (starts_with(string, "infinity") ? 8 : 3);
		return result.to_float();
	}
	if (starts_with(string, "nan")) {
		result.nan = true;
		string += 3;
		*number_end = string;
		if (*string == '(') {
			do
				string++;
			while (hex_digit(*string) < 16 || (*string >= 'a' && *string <= 'z')
					|| (*string >= 'A' && *string <= 'Z') || *string == '_');
			if (*string == ')')
				*number_end = string + 1;
		}
		return result.to_float();
	}

	size_t point_size = 0;
	while (point[point_size])
		point_size++;
	auto is_point = [&](const Char *at) {
		for (size_t i = 0; i < point_size; i++) {
			if (at[i] != point[i])
				return false;
		}
		return point_size != 0;
	};

	bool hex = false;
	if (string[0] == '0' && (string[1] == 'x' || string[1] == 'X')) {
		const Char *next = string + 2;
		if (is_point(next))
			next += point_size;
		// Otherwise this is a zero with an x after it.
		hex = hex_digit(*next) < 16;
	}
	if (hex)
		string += 2;
	int radix = hex ? 16 : 10;

	const Char *at = string;
	const Char *digits_end;
	int64_t integer_digits = 0;
	int64_t digit_count = 0;
	for (; hex_digit(*at) < radix; at++)
		integer_digits++;
	digit_count = integer_digits;
	digits_end = at;
	if (is_point(at)) {
		for (at += point_size; hex_digit(*at) < radix; at++)
			digit_count++;
		digits_end = at;
	}
	if (!digit_count)
		return 0;

	int64_t exponent = 0;
	if (*at == (hex ? 'p' : 'e') || *at == (hex ? 'P' : 'E')) {
		at++;
		bool negative = *at == '-';
		if (*at == '+' || *at == '-')
			at++;
		if (hex_digit(*at) < 10) {
			for (; hex_digit(*at) < 10; at++) {
				// Large enough to not depend on how many digits there are.
				if (exponent < int64_t{1} << 58)
					exponent = exponent * 10 + (*at - '0');
			}
			if (negative)
				exponent = -exponent;
			digits_end = at;
		}
	}
	*number_end = digits_end;

	auto each_digit = [&](auto &&function) {
		const Char *next = string;
		for (int64_t i = 0; i < digit_count; i++) {
			if (i == integer_digits)
				next += point_size;
			if (!function(hex_digit(*next++), i))
				break;
		}
	};

	if (hex) {
		bool rest = false;
		exponent += 4 * integer_digits;
		each_digit([&](int digit, int64_t) {
			if (result.mantissa >> 120) {
				rest |= digit != 0;
			} else {
				result.mantissa = result.mantissa * 16 + digit;
				exponent -= 4;
			}
			return true;
		});
		if (!result.mantissa)
			return result.to_float();
		int bits = bit_length(result.mantissa);
		if (exponent + bits > E::max_exponent) {
			result.infinite = true;
			*out_of_range = true;
			return result.to_float();
		}
		int64_t wanted = exponent + bits - E::mantissa_bits;
		if (wanted < B::min_exponent)
			wanted = B::min_exponent;
		int compared = -1;
		bool inexact = false;
		if (wanted > exponent) {
			int64_t shift = wanted - exponent;
			if (shift > bits + 1) {
				result.mantissa = 0;
				inexact = true;
			} else {
				uint128 half = uint128{1} << (shift - 1);
				uint128 cut = result.mantissa & (half | (half - 1));
				inexact = cut || rest;
				compared = cut != half ? (cut < half ? -1 : 1) : rest ? 1 : 0;
				result.mantissa = result.mantissa >> (shift - 1) >> 1;
			}
		} else {
			result.mantissa <<= exponent - wanted;
		}
		result.exponent = static_cast<int>(wanted);
		result.round(compared, inexact, out_of_range);
		return result.to_float();
	}

	Decimal<T> decimal;
	int used = 0;
	bool overflow = false;
	bool underflow = false;
	each_digit([&](int digit, int64_t i) {
		if (!digit && !used)
			return true;
		int64_t position = integer_digits - 1 - i + exponent;
		if (!used) {
			overflow = position > E::max_exponent * 31 / 100;
			underflow = position < B::min_exponent * 31 / 100;
			if (overflow || underflow)
				return false;
		}
		if (used < E::max_digits) {
			decimal.add_digit(static_cast<int>(position), digit);
			used++;
			return true;
		}
		if (digit)
			decimal.add_digit(static_cast<int>(position < B::min_exponent - E::max_digits
					? B::min_exponent - E::max_digits : position), 1);
		return !digit;
	});
	bool negative = result.negative;
	if (overflow || underflow) {
		result.infinite = overflow;
		*out_of_range = true;
	} else if (used) {
		decimal.trim();
		result = decimal.to_binary(out_of_range);
		result.negative = negative;
	}
	return result.to_float();
}

// Printing

struct Options {
	int width = 0;
	int precision = -1; // Negative for the default.
	bool left_justify = false;
	bool always_sign = false;
	bool space_sign = false;
	bool alternative = false;
	bool fill_zeros = false;
	bool group = false;
};

template<typename Char>
struct Locale {
	const Char *point;
	const Char *separator;
	const char *grouping;
};

// Print as printf does with the conversion, one of "aAeEfFgG". Calls append with each
// character.
template<typename T, typename Char, typename Append>
void print(T number, char conversion, const Options &options, const Locale<Char> &locale, Append &&append) {
	using B = Binary<T>;
	auto value = B::from(number);
	bool capital = conversion >= 'A' && conversion <= 'Z';
	char kind = capital ? conversion - 'A' + 'a' : conversion;
	char sign = value.negative ? '-' : options.always_sign ? '+' : options.space_sign ? ' ' : 0;

	auto length = [](const Char *string) {
		int size = 0;
		while (string[size])
			size++;
		return size;
	};
	auto text = [&](const Char *string) {
		while (*string)
			append(*string++);
	};
	auto repeat = [&](char c, int count) {
		for (int i = 0; i < count; i++)
			append(Char(c));
	};
	// The body prints as many characters as its size.
	auto pad = [&](int size, bool zeros, auto &&prefix, auto &&body) {
		int padding = options.width - size - (sign != 0);
		if (!options.left_justify && !zeros)
			repeat(' ', padding);
		if (sign)
			append(Char(sign));
		prefix();
		if (!options.left_justify && zeros)
			repeat('0', padding);
		body();
		if (options.left_justify)
			repeat(' ', padding);
	};
	auto nothing = [] {};

	if (value.infinite || value.nan) {
		const char *name = value.nan ? (capital ? "NAN" : "nan") : (capital ? "INF" : "inf");
		pad(3, false, nothing, [&] {
			for (int i = 0; i < 3; i++)
				append(Char(name[i]));
		});
		return;
	}

	char exponent_text[8];
	int exponent_size = 0;
	auto set_exponent = [&](char letter, int exponent, int min_digits) {
		char reversed[8];
		int count = 0;
		for (int left = exponent < 0 ? -exponent : exponent; left || count < min_digits; left /= 10)
			reversed[count++] = '0' + left % 10;
		exponent_text[exponent_size++] = capital ? letter - 'a' + 'A' : letter;
		exponent_text[exponent_size++] = exponent < 0 ? '-' : '+';
		while (count)
			exponent_text[exponent_size++] = reversed[--count];
	};
	auto print_exponent = [&] {
		for (int i = 0; i < exponent_size; i++)
			append(Char(exponent_text[i]));
	};
	int precision = options.precision;

	if (kind == 'a') {
		constexpr int all_digits = B::fraction_bits / 4 + (B::fraction_bits % 4 != 0);
		constexpr int point_bit = all_digits * 4;
		uint128 mantissa = value.mantissa;
		int exponent = 0;
		if (mantissa) {
			int shift = point_bit + 1 - bit_length(mantissa);
			mantissa <<= shift;
			exponent = value.exponent - shift + point_bit;
		}
		if (precision < 0) {
			precision = all_digits;
			while (precision && !((mantissa >> (4 * (all_digits - precision))) & 15))
				precision--;
		} else if (precision < all_digits) {
			int shift = 4 * (all_digits - precision);
			uint128 half = uint128{1} << (shift - 1);
			uint128 cut = mantissa & (half | (half - 1));
			mantissa = mantissa >> shift;
			if (cut > half || (cut == half && (mantissa & 1)))
				mantissa++;
			mantissa <<= shift;
		}
		set_exponent('p', exponent, 1);
		bool has_point = precision || options.alternative;
		const char *digits = capital ? "0123456789ABCDEF" : "0123456789abcdef";
		pad(3 + (has_point ? length(locale.point) : 0) + precision + exponent_size, options.fill_zeros,
				[&] {
					append(Char('0'));
					append(Char(capital ? 'X' : 'x'));
				},
				[&] {
					append(Char('0' + static_cast<int>(mantissa >> point_bit)));
					if (has_point)
						text(locale.point);
					for (int i = 1; i <= precision; i++)
						append(Char(i > all_digits ? '0'
								: digits[static_cast<int>(mantissa >> (4 * (all_digits - i))) & 15]));
					print_exponent();
				});
		return;
	}

	Decimal<T> decimal;
	while (value.mantissa && !(value.mantissa & 1) && value.exponent < 0) {
		value.mantissa >>= 1;
		value.exponent++;
	}
	if (value.mantissa)
		decimal.set(value.mantissa, value.exponent);

	if (precision < 0)
		precision = 6;
	// No number has digits after this many.
	auto round_after = [&](int64_t position) {
		if (position > -(int64_t{1} << 20))
			decimal.round_to(static_cast<int>(position));
	};
	if (kind == 'g') {
		if (!precision)
			precision = 1;
		round_after(int64_t{decimal.highest()} - precision + 1);
		int exponent = decimal.highest();
		kind = exponent >= -4 && exponent < precision ? 'f' : 'e';
		precision -= kind == 'f' ? exponent + 1 : 1;
		if (!options.alternative) {
			int needed = (kind == 'f' ? 0 : exponent) - decimal.lowest();
			if (needed < 0)
				needed = 0;
			if (precision > needed)
				precision = needed;
		}
	} else if (kind == 'e') {
		round_after(int64_t{decimal.highest()} - precision);
	} else {
		round_after(-int64_t{precision});
	}

	int highest = decimal.highest();
	int last_integer = 0;
	if (kind == 'e') {
		last_integer = highest;
		set_exponent('e', highest, 2);
	} else if (highest < 0) {
		highest = 0;
	}

	// Whether there is a separator between a digit and the one before it.
	bool groups = options.group && kind == 'f' && *locale.separator;
	auto separated = [&](int position) {
		const char *size = locale.grouping;
		int border = 0;
		while (border <= position) {
			if (*size <= 0 || *size == 127)
				return false;
			border += *size;
			if (size[1])
				size++;
		}
		return border == position + 1 && position < highest;
	};
	int separators = 0;
	if (groups) {
		for (int i = 0; i < highest; i++)
			separators += separated(i);
	}

	bool has_point = precision || options.alternative;
	int size = highest - last_integer + 1 + separators * length(locale.separator)
			+ (has_point ? length(locale.point) : 0) + precision + exponent_size;
	pad(size, options.fill_zeros, nothing, [&] {
		for (int i = highest; i >= last_integer; i--) {
			if (groups && i < highest && separated(i))
				text(locale.separator);
			append(Char('0' + decimal.digit(i)));
		}
		if (has_point)
			text(locale.point);
		for (int i = 1; i <= precision; i++)
			append(Char('0' + decimal.digit(last_integer - i)));
		print_exponent();
	});
}

} // namespace os::float_text
