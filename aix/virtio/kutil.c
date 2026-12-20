/*
 * String functions and a microsecond delay for the kernel extensions: see
 * kutil.h.  Byte loops; nothing here is on a hot path.
 */
#include <sys/types.h>
#include <sys/time.h>

#include "kutil.h"

void *
memcpy(void *d, const void *s, size_t n)
{
	unsigned char *a = d;
	const unsigned char *b = s;

	while (n-- > 0)
		*a++ = *b++;
	return d;
}

void *
memmove(void *d, const void *s, size_t n)
{
	unsigned char *a = d;
	const unsigned char *b = s;

	if (a <= b || a >= b + n)
		return memcpy(d, s, n);
	while (n-- > 0)
		a[n] = b[n];
	return d;
}

void *
memset(void *d, int c, size_t n)
{
	unsigned char *a = d;

	while (n-- > 0)
		*a++ = (unsigned char)c;
	return d;
}

int
memcmp(const void *x, const void *y, size_t n)
{
	const unsigned char *a = x, *b = y;

	for (; n > 0; n--, a++, b++)
		if (*a != *b)
			return *a - *b;
	return 0;
}

size_t
strlen(const char *s)
{
	const char *p = s;

	while (*p != 0)
		p++;
	return (size_t)(p - s);
}

int
strcmp(const char *a, const char *b)
{
	while (*a != 0 && *a == *b) {
		a++;
		b++;
	}
	return (unsigned char)*a - (unsigned char)*b;
}

int
strncmp(const char *a, const char *b, size_t n)
{
	for (; n > 0; n--, a++, b++) {
		if (*a != *b)
			return (unsigned char)*a - (unsigned char)*b;
		if (*a == 0)
			return 0;
	}
	return 0;
}

void
kstrlcpy(char *d, const char *s, size_t n)
{
	if (n == 0)
		return;
	while (--n > 0 && *s != 0)
		*d++ = *s++;
	*d = 0;
}

void
kdelay_us(unsigned int us)
{
	struct timestruc_t start, now;
	long long ns;

	curtime(&start);
	do {
		curtime(&now);
		ns = (long long)(now.tv_sec - start.tv_sec) * 1000000000LL +
		    (now.tv_nsec - start.tv_nsec);
	} while (ns >= 0 && ns < (long long)us * 1000);
}
