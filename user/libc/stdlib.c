#include <ctype.h>
#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>

static int digit_value(unsigned char c)
{
	if (c >= '0' && c <= '9')
		return c - '0';
	if (c >= 'a' && c <= 'z')
		return c - 'a' + 10;
	if (c >= 'A' && c <= 'Z')
		return c - 'A' + 10;
	return -1;
}

static unsigned long long parse_int(const char *nptr, char **endptr, int base,
				    unsigned long long pos_limit, unsigned long long neg_limit,
				    int *out_neg, int *out_overflow)
{
	const char *p = nptr;
	int neg = 0;
	int overflow = 0;
	int any = 0;
	unsigned long long acc = 0;

	*out_neg = 0;
	*out_overflow = 0;
	if (base != 0 && (base < 2 || base > 36)) {
		errno = EINVAL;
		if (endptr)
			*endptr = (char *)nptr;
		return 0;
	}
	while (isspace((unsigned char)*p))
		p++;
	if (*p == '+') {
		p++;
	} else if (*p == '-') {
		neg = 1;
		p++;
	}
	if (base == 0) {
		if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X') &&
		    digit_value((unsigned char)p[2]) >= 0 &&
		    digit_value((unsigned char)p[2]) < 16) {
			base = 16;
			p += 2;
		} else if (p[0] == '0') {
			base = 8;
		} else {
			base = 10;
		}
	} else if (base == 16) {
		if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X') &&
		    digit_value((unsigned char)p[2]) >= 0 &&
		    digit_value((unsigned char)p[2]) < 16)
			p += 2;
	}

	unsigned long long limit = neg ? neg_limit : pos_limit;
	unsigned long long ubase = (unsigned long long)base;

	for (;;) {
		int d = digit_value((unsigned char)*p);

		if (d < 0 || d >= base)
			break;
		any = 1;
		if (!overflow) {
			if (acc > (limit - (unsigned long long)d) / ubase)
				overflow = 1;
			else
				acc = acc * ubase + (unsigned long long)d;
		}
		p++;
	}

	if (endptr)
		*endptr = (char *)(any ? p : nptr);
	*out_neg = neg;
	*out_overflow = overflow;
	return acc;
}

long strtol(const char *nptr, char **endptr, int base)
{
	int neg, overflow;
	unsigned long long acc = parse_int(nptr, endptr, base,
					   (unsigned long long)LONG_MAX,
					   (unsigned long long)LONG_MAX + 1ULL,
					   &neg, &overflow);

	if (overflow) {
		errno = ERANGE;
		return neg ? LONG_MIN : LONG_MAX;
	}
	if (neg)
		return acc == (unsigned long long)LONG_MAX + 1ULL ? LONG_MIN : -(long)acc;
	return (long)acc;
}

long long strtoll(const char *nptr, char **endptr, int base)
{
	int neg, overflow;
	unsigned long long acc = parse_int(nptr, endptr, base,
					   (unsigned long long)LLONG_MAX,
					   (unsigned long long)LLONG_MAX + 1ULL,
					   &neg, &overflow);

	if (overflow) {
		errno = ERANGE;
		return neg ? LLONG_MIN : LLONG_MAX;
	}
	if (neg)
		return acc == (unsigned long long)LLONG_MAX + 1ULL ? LLONG_MIN : -(long long)acc;
	return (long long)acc;
}

unsigned long strtoul(const char *nptr, char **endptr, int base)
{
	int neg, overflow;
	unsigned long long acc = parse_int(nptr, endptr, base,
					   (unsigned long long)ULONG_MAX,
					   (unsigned long long)ULONG_MAX,
					   &neg, &overflow);

	if (overflow) {
		errno = ERANGE;
		return ULONG_MAX;
	}
	return neg ? (unsigned long)(0UL - (unsigned long)acc) : (unsigned long)acc;
}

unsigned long long strtoull(const char *nptr, char **endptr, int base)
{
	int neg, overflow;
	unsigned long long acc = parse_int(nptr, endptr, base,
					   ULLONG_MAX, ULLONG_MAX,
					   &neg, &overflow);

	if (overflow) {
		errno = ERANGE;
		return ULLONG_MAX;
	}
	return neg ? (0ULL - acc) : acc;
}

intmax_t strtoimax(const char *nptr, char **endptr, int base)
{
	return (intmax_t)strtoll(nptr, endptr, base);
}

uintmax_t strtoumax(const char *nptr, char **endptr, int base)
{
	return (uintmax_t)strtoull(nptr, endptr, base);
}

int atoi(const char *nptr)
{
	return (int)strtol(nptr, NULL, 10);
}

long atol(const char *nptr)
{
	return strtol(nptr, NULL, 10);
}

long long atoll(const char *nptr)
{
	return strtoll(nptr, NULL, 10);
}

int abs(int x)
{
	return x < 0 ? -x : x;
}

long labs(long x)
{
	return x < 0 ? -x : x;
}

long long llabs(long long x)
{
	return x < 0 ? -x : x;
}

static void swap_bytes(unsigned char *a, unsigned char *b, size_t size)
{
	while (size--) {
		unsigned char tmp = *a;

		*a++ = *b;
		*b++ = tmp;
	}
}

static void sift_down(unsigned char *base, size_t start, size_t end, size_t size,
		      int (*compar)(const void *, const void *))
{
	size_t root = start;

	while (root * 2 + 1 < end) {
		size_t child = root * 2 + 1;

		if (child + 1 < end &&
		    compar(base + child * size, base + (child + 1) * size) < 0)
			child++;
		if (compar(base + root * size, base + child * size) >= 0)
			return;
		swap_bytes(base + root * size, base + child * size, size);
		root = child;
	}
}

void qsort(void *base, size_t nmemb, size_t size,
	   int (*compar)(const void *, const void *))
{
	unsigned char *arr = base;

	if (nmemb < 2 || !size)
		return;
	for (size_t start = nmemb / 2; start > 0; start--)
		sift_down(arr, start - 1, nmemb, size, compar);
	for (size_t end = nmemb - 1; end > 0; end--) {
		swap_bytes(arr, arr + end * size, size);
		sift_down(arr, 0, end, size, compar);
	}
}

void *bsearch(const void *key, const void *base, size_t nmemb, size_t size,
	      int (*compar)(const void *, const void *))
{
	const unsigned char *arr = base;
	size_t lo = 0, hi = nmemb;

	while (lo < hi) {
		size_t mid = lo + (hi - lo) / 2;
		const void *elem = arr + mid * size;
		int cmp = compar(key, elem);

		if (cmp == 0)
			return (void *)elem;
		if (cmp < 0)
			hi = mid;
		else
			lo = mid + 1;
	}
	return NULL;
}
