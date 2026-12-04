/*
 * Decimal text to and from binary floating point by unrounded scaling, as https://research.swtch.com/fp describes:
 * shortest round-trip formatting of doubles and floats, and correctly rounded parsing of doubles.
 *
 * Ported from rsc/fpfmt, under its license:
 *
 * Copyright (c) 2009 The Go Authors. All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without modification, are permitted provided that the
 * following conditions are met:
 *
 *    * Redistributions of source code must retain the above copyright notice, this list of conditions and the following
 *      disclaimer.
 *    * Redistributions in binary form must reproduce the above copyright notice, this list of conditions and the
 *      following disclaimer in the documentation and/or other materials provided with the distribution.
 *    * Neither the name of Google Inc. nor the names of its contributors may be used to endorse or promote products
 *      derived from this software without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES,
 * INCLUDING, BUT NOT LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE
 * DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT OWNER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
 * SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR
 * SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY,
 * WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
 * OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */
#include <hl.h>
#include <math.h>

typedef struct { uint64_t hi, lo; } fp_pow10;
#include "float_text_table.h"

#if defined(_MSC_VER) && !defined(__clang__)
#	include <intrin.h>
#endif

/* An unrounded value: the integer part above two bits, the half bit, and a sticky bit for anything below it. */
typedef uint64_t unrounded;

static uint64_t fp_floor( unrounded u ) { return u >> 2; }
static uint64_t fp_round( unrounded u ) { return (u + 1 + ((u >> 2) & 1)) >> 2; }
static uint64_t fp_ceil( unrounded u ) { return (u + 3) >> 2; }

static void fp_mul64( uint64_t x, uint64_t y, uint64_t *hi, uint64_t *lo ) {
#if defined(__SIZEOF_INT128__)
	unsigned __int128 product = (unsigned __int128)x * y;
	*hi = (uint64_t)(product >> 64);
	*lo = (uint64_t)product;
#elif defined(_MSC_VER) && defined(_M_X64)
	*lo = _umul128(x,y,hi);
#elif defined(_MSC_VER) && defined(_M_ARM64)
	*hi = __umulh(x,y);
	*lo = x * y;
#else
	uint64_t x0 = (uint32_t)x, x1 = x >> 32, y0 = (uint32_t)y, y1 = y >> 32;
	uint64_t p00 = x0 * y0, p01 = x0 * y1, p10 = x1 * y0, p11 = x1 * y1;
	uint64_t middle = p10 + (p00 >> 32) + (uint32_t)p01;
	*hi = p11 + (middle >> 32) + (p01 >> 32);
	*lo = (middle << 32) | (uint32_t)p00;
#endif
}

static int fp_bit_length( uint64_t x ) {
	int length = 0;
	if( x >> 32 ) { x >>= 32; length += 32; }
	if( x >> 16 ) { x >>= 16; length += 16; }
	if( x >> 8 ) { x >>= 8; length += 8; }
	if( x >> 4 ) { x >>= 4; length += 4; }
	if( x >> 2 ) { x >>= 2; length += 2; }
	if( x >> 1 ) { x >>= 1; length += 1; }
	return length + (int)x;
}

/* floor(value / 2^shift), also for negative values, where >> on a signed int is implementation-defined. */
static int fp_floor_shift( int value, int shift ) {
	return value >= 0 ? value >> shift : -((-value + (1 << shift) - 1) >> shift);
}

/* floor(x * log10(2)) and floor(x * log2(10)) */
static int fp_log10_pow2( int x ) { return fp_floor_shift(x * 78913,18); }
static int fp_log2_pow10( int x ) { return fp_floor_shift(x * 108853,15); }

/* unround(x * 2^e * 10^p) for left-justified x, where s = -(e + log2_pow10(p) + 3). */
static unrounded fp_uscale( uint64_t x, int p, int s ) {
	const fp_pow10 *pm = &fp_pow10_table[p - FP_POW10_MIN];
	uint64_t hi, mid, sticky = 1;
	fp_mul64(x,pm->hi,&hi,&mid);
	if( (hi & (((uint64_t)1 << (s & 63)) - 1)) == 0 ) {
		uint64_t mid2, low;
		fp_mul64(x,pm->lo,&mid2,&low);
		sticky = mid - mid2 > 1;
		hi -= mid < mid2;
	}
	return (s < 64 ? hi >> s : 0) | sticky;
}


/* Removes trailing zeros from x * 10^*p by multiplying with inverses of powers of five. */
static uint64_t fp_trim_zeros( uint64_t x, int *p ) {
#	define FP_ROTR(v,n) (((v) >> (n)) | ((v) << (64 - (n))))
	uint64_t d = FP_ROTR(x * 0xcccccccccccccccdu,1);
	if( d > UINT64_MAX / 10 ) return x;
	x = d; *p += 1;
	d = FP_ROTR(x * 0xc767074b22e90e21u,8);
	if( d <= UINT64_MAX / 100000000 ) { x = d; *p += 8; }
	d = FP_ROTR(x * 0xd288ce703afb7e91u,4);
	if( d <= UINT64_MAX / 10000 ) { x = d; *p += 4; }
	d = FP_ROTR(x * 0x8f5c28f5c28f5c29u,2);
	if( d <= UINT64_MAX / 100 ) { x = d; *p += 2; }
	d = FP_ROTR(x * 0xcccccccccccccccdu,1);
	if( d <= UINT64_MAX / 10 ) { x = d; *p += 1; }
	return x;
#	undef FP_ROTR
}

/*
 * The shortest d * 10^p that rounds back to m * 2^e, m left-justified to 64 bits. `zero_bits` is 64 minus the format's
 * precision and `min_exponent` the e of its smallest normal value.
 */
static uint64_t fp_short( uint64_t m, int e, int zero_bits, int min_exponent, int *p ) {
	uint64_t min, max, d;
	unrounded umin, umax;
	int z = zero_bits, odd, s;
	if( m == (uint64_t)1 << 63 && e > min_exponent ) {
		/* A power of two: the gap below is half the gap above. */
		*p = -fp_floor_shift((e + z) * 631305 - 261663,21);
		min = m - ((uint64_t)1 << (z - 2));
	} else {
		if( e < min_exponent ) z = zero_bits + (min_exponent - e);
		*p = -fp_log10_pow2(e + z);
		min = m - ((uint64_t)1 << (z - 1));
	}
	max = m + ((uint64_t)1 << (z - 1));
	odd = (int)(m >> z) & 1;
	s = -(e + fp_log2_pow10(*p) + 3);
	umin = fp_uscale(min,*p,s) + odd;
	umax = fp_uscale(max,*p,s) - odd;
	d = fp_floor(umax) / 10;
	if( d * 10 >= fp_ceil(umin) ) {
		*p = -(*p - 1);
		return fp_trim_zeros(d,p);
	}
	d = fp_ceil(umin);
	if( d < fp_floor(umax) ) d = fp_round(fp_uscale(m,*p,s));
	*p = -*p;
	return d;
}

static uint64_t fp_short_double( double value, int *exponent ) {
	uint64_t bits, m;
	int e, field;
	memcpy(&bits,&value,8);
	m = ((uint64_t)1 << 63) | ((bits & (((uint64_t)1 << 52) - 1)) << 11);
	field = (int)((bits >> 52) & 0x7ff);
	if( field == 0 ) {
		int shift;
		m &= ~((uint64_t)1 << 63);
		shift = 64 - fp_bit_length(m);
		m <<= shift;
		e = -1085 - shift;
	} else
		e = field - 1 - 1085;
	return fp_short(m,e,11,-1085,exponent);
}

static uint64_t fp_short_float( float value, int *exponent ) {
	uint32_t bits;
	uint64_t m;
	int e, field;
	memcpy(&bits,&value,4);
	m = ((uint64_t)1 << 63) | ((uint64_t)(bits & ((1u << 23) - 1)) << 40);
	field = (int)((bits >> 23) & 0xff);
	if( field == 0 ) {
		int shift;
		m &= ~((uint64_t)1 << 63);
		shift = 64 - fp_bit_length(m);
		m <<= shift;
		e = -189 - shift;
	} else
		e = field - 1 - 189;
	return fp_short(m,e,40,-189,exponent);
}

static double fp_from_bits( uint64_t bits ) {
	double value;
	memcpy(&value,&bits,8);
	return value;
}

/* d * 10^p rounded to the nearest double; d is nonzero and below 2^64. */
static double fp_parse_scaled( uint64_t d, int p ) {
	int b, lp, e, s, biased;
	unrounded u;
	uint64_t m;
	if( p < FP_POW10_MIN ) return 0;
	if( p > FP_POW10_MAX ) return INFINITY;
	b = fp_bit_length(d);
	lp = fp_log2_pow10(p);
	e = 53 - b - lp;
	if( e > 1074 ) e = 1074;
	s = -(e - (64 - b) + lp + 3);
	u = fp_uscale(d << (64 - b),p,s);
	if( u >= ((uint64_t)1 << 55) - 2 ) {
		u = (u >> 1) | (u & 1);
		e--;
	}
	m = fp_round(u);
	if( !(m & ((uint64_t)1 << 52)) ) return fp_from_bits(m);
	biased = 1075 - e;
	if( biased >= 2047 ) return INFINITY;
	return fp_from_bits((m & ~((uint64_t)1 << 52)) | ((uint64_t)biased << 52));
}

/* Digits past this many only matter as a sticky bit: a halfway point between doubles has fewer significant digits. */
#define FP_EXACT_DIGITS 800
/* Enough 32-bit limbs for 800 digits scaled by 10^348 and 2^1076. */
#define FP_BIG_LIMBS 200

typedef struct {
	int length;
	uint32_t limbs[FP_BIG_LIMBS];
} fp_big;

static void fp_big_mul_add( fp_big *x, uint32_t factor, uint32_t addend ) {
	uint64_t carry = addend;
	int i;
	for( i = 0; i < x->length; i++ ) {
		carry += (uint64_t)x->limbs[i] * factor;
		x->limbs[i] = (uint32_t)carry;
		carry >>= 32;
	}
	if( carry ) x->limbs[x->length++] = (uint32_t)carry;
}

static void fp_big_mul_pow5( fp_big *x, int count ) {
	while( count >= 13 ) { fp_big_mul_add(x,1220703125u,0); count -= 13; }
	if( count > 0 ) {
		uint32_t factor = 1;
		while( count-- > 0 ) factor *= 5;
		fp_big_mul_add(x,factor,0);
	}
}

static void fp_big_shift_left( fp_big *x, int count ) {
	int words = count >> 5, bits = count & 31, i;
	if( x->length == 0 ) return;
	if( bits ) {
		uint32_t carry = 0;
		for( i = 0; i < x->length; i++ ) {
			uint32_t limb = x->limbs[i];
			x->limbs[i] = (limb << bits) | carry;
			carry = limb >> (32 - bits);
		}
		if( carry ) x->limbs[x->length++] = carry;
	}
	if( words ) {
		memmove(x->limbs + words,x->limbs,x->length * sizeof(uint32_t));
		memset(x->limbs,0,words * sizeof(uint32_t));
		x->length += words;
	}
}

static int fp_big_compare( const fp_big *x, const fp_big *y ) {
	int i;
	if( x->length != y->length ) return x->length < y->length ? -1 : 1;
	for( i = x->length - 1; i >= 0; i-- )
		if( x->limbs[i] != y->limbs[i] ) return x->limbs[i] < y->limbs[i] ? -1 : 1;
	return 0;
}

/*
 * Chooses between the adjacent doubles `low` and its successor for the decimal `digits` (count digits, no leading
 * zero) times 10^exponent, by comparing exactly with the halfway point between them. `more` says nonzero digits were
 * cut after the ones given.
 */
static double fp_parse_exact( const char *digits, int count, int exponent, int more, double low ) {
	fp_big decimal, halfway;
	uint64_t bits, m;
	int e, field, i, two_decimal = 0, two_halfway = 0, order;
	decimal.length = 0;
	for( i = 0; i < count; i++ ) {
		fp_big_mul_add(&decimal,10,(uint32_t)(digits[i] - '0'));
	}
	memcpy(&bits,&low,8);
	field = (int)(bits >> 52);
	m = bits & (((uint64_t)1 << 52) - 1);
	if( field == 0 ) e = -1074; else { m |= (uint64_t)1 << 52; e = field - 1075; }
	m = 2 * m + 1;
	halfway.length = 0;
	if( m >> 32 ) { halfway.limbs[0] = (uint32_t)m; halfway.limbs[1] = (uint32_t)(m >> 32); halfway.length = 2; }
	else { halfway.limbs[0] = (uint32_t)m; halfway.length = 1; }
	/* decimal * 10^exponent against halfway * 2^(e - 1) */
	if( exponent >= 0 ) { fp_big_mul_pow5(&decimal,exponent); two_decimal += exponent; }
	else { fp_big_mul_pow5(&halfway,-exponent); two_halfway -= exponent; }
	if( e - 1 >= 0 ) two_halfway += e - 1; else two_decimal += 1 - e;
	if( two_decimal > two_halfway ) { two_decimal -= two_halfway; two_halfway = 0; }
	else { two_halfway -= two_decimal; two_decimal = 0; }
	fp_big_shift_left(&decimal,two_decimal);
	fp_big_shift_left(&halfway,two_halfway);
	order = fp_big_compare(&decimal,&halfway);
	if( order < 0 || (order == 0 && !more && !(bits & 1)) ) return low;
	return fp_from_bits(bits + 1);
}

static int fp_lower( int c ) { return c >= 'A' && c <= 'Z' ? c + 32 : c; }

static int fp_has_word( const uchar *text, int length, int at, const char *word ) {
	int i;
	for( i = 0; word[i]; i++ )
		if( at + i >= length || fp_lower(text[at + i]) != word[i] ) return 0;
	return 1;
}

/*
 * Reads [sign] (digits [. digits] | . digits) [e [sign] digits], or inf, infinity or nan in any case, from UTF-16 text,
 * rounding to the nearest double, ties to even, however many digits there are. *consumed is 0 when there is no number.
 * Allocates nothing.
 */
HL_PRIM double hl_parse_double( const uchar *text, int length, int *consumed ) {
	char digits[FP_EXACT_DIGITS];
	int position = 0, negative = 0, count = 0, seen = 0, exponent = 0, more = 0, scaled;
	uint64_t d = 0;
	double result, high;
	*consumed = 0;
	if( position < length && (text[position] == '+' || text[position] == '-') ) negative = text[position++] == '-';
	if( fp_has_word(text,length,position,"inf") ) {
		*consumed = position + (fp_has_word(text,length,position,"infinity") ? 8 : 3);
		return negative ? -INFINITY : INFINITY;
	}
	if( fp_has_word(text,length,position,"nan") ) {
		*consumed = position + 3;
		return NAN;
	}
	/* Significant digits: the first 19 go to d, the first FP_EXACT_DIGITS to `digits`, the rest set `more`. */
	while( position < length && text[position] >= '0' && text[position] <= '9' ) {
		int digit = text[position++] - '0';
		seen++;
		if( count == 0 && digit == 0 ) continue;
		if( count < 19 ) d = d * 10 + (uint64_t)digit; else exponent++;
		if( count < FP_EXACT_DIGITS ) digits[count] = (char)('0' + digit); else if( digit ) more = 1;
		count++;
	}
	if( position < length && text[position] == '.' ) {
		position++;
		while( position < length && text[position] >= '0' && text[position] <= '9' ) {
			int digit = text[position++] - '0';
			seen++;
			if( count == 0 && digit == 0 ) { exponent--; continue; }
			if( count < 19 ) { d = d * 10 + (uint64_t)digit; exponent--; }
			if( count < FP_EXACT_DIGITS ) digits[count] = (char)('0' + digit); else if( digit ) more = 1;
			count++;
		}
	}
	if( seen == 0 ) return 0;
	if( position < length && (text[position] == 'e' || text[position] == 'E') ) {
		int cursor = position + 1, exponent_negative = 0, value = 0, exponent_digits = 0;
		if( cursor < length && (text[cursor] == '+' || text[cursor] == '-') ) exponent_negative = text[cursor++] == '-';
		while( cursor < length && text[cursor] >= '0' && text[cursor] <= '9' ) {
			if( value < 100000 ) value = value * 10 + (text[cursor] - '0');
			cursor++;
			exponent_digits++;
		}
		if( exponent_digits > 0 ) {
			exponent += exponent_negative ? -value : value;
			position = cursor;
		}
	}
	*consumed = position;
	if( d == 0 ) return negative ? -0.0 : 0.0;
	/* count - 19 digits beyond d were dropped; any nonzero one leaves the value strictly between d and d + 1. */
	scaled = count > 19 ? 19 : count;
	if( scaled - 1 + exponent >= 309 ) result = INFINITY;
	else {
		int i, cut = 0;
		for( i = 19; i < count && i < FP_EXACT_DIGITS; i++ ) if( digits[i] != '0' ) { cut = 1; break; }
		result = fp_parse_scaled(d,exponent);
		if( cut || more ) {
			high = fp_parse_scaled(d + 1,exponent);
			if( high != result ) {
				int exact = count < FP_EXACT_DIGITS ? count : FP_EXACT_DIGITS;
				result = fp_parse_exact(digits,exact,exponent + 19 - exact,more,result);
			}
		}
	}
	return negative ? -result : result;
}

/*
 * Formats a value the way Std.string does: the shortest digits that read back as the same double (or float, when
 * `single`), in fixed notation when the decimal point falls within 21 digits left and 6 right of them, else in
 * scientific notation. `output` needs 32 characters. Allocates nothing.
 */
int hl_format_float( uchar *output, double value, int single ) {
	static const char *nan_text = "NaN", *infinity_text = "-Infinity";
	char digits[20];
	const char *special = NULL;
	uint64_t d;
	int exponent, count = 0, point, length = 0, index;
	if( isnan(value) ) special = nan_text;
	else if( isinf(value) ) special = value < 0 ? infinity_text : infinity_text + 1;
	else if( value == 0 ) special = "0";
	if( special ) {
		while( special[length] ) { output[length] = (uchar)special[length]; length++; }
		output[length] = 0;
		return length;
	}
	if( value < 0 ) output[length++] = '-';
	d = single ? fp_short_float((float)fabs(value),&exponent) : fp_short_double(fabs(value),&exponent);
	for( ; d; d /= 10 ) digits[count++] = (char)('0' + d % 10);
	point = count + exponent;
	if( point > 21 || point <= -6 ) {
		int power = point - 1, magnitude = power < 0 ? -power : power;
		output[length++] = (uchar)digits[count - 1];
		if( count > 1 ) {
			output[length++] = '.';
			for( index = count - 2; index >= 0; index-- ) output[length++] = (uchar)digits[index];
		}
		output[length++] = 'e';
		output[length++] = power < 0 ? '-' : '+';
		if( magnitude >= 100 ) output[length++] = (uchar)('0' + magnitude / 100);
		if( magnitude >= 10 ) output[length++] = (uchar)('0' + magnitude / 10 % 10);
		output[length++] = (uchar)('0' + magnitude % 10);
	} else if( point <= 0 ) {
		output[length++] = '0';
		output[length++] = '.';
		for( index = point; index < 0; index++ ) output[length++] = '0';
		for( index = count - 1; index >= 0; index-- ) output[length++] = (uchar)digits[index];
	} else {
		for( index = 0; index < count || index < point; index++ ) {
			if( index == point ) output[length++] = '.';
			output[length++] = index < count ? (uchar)digits[count - 1 - index] : '0';
		}
	}
	output[length] = 0;
	return length;
}

/* Formats a double the way Std.string does, without going through a buffer object. `output` needs 32 characters. */
HL_PRIM int hl_format_double( uchar *output, double value ) {
	return hl_format_float(output,value,0);
}
