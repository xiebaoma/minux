#include <ctype.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>

void *memset(void *s, int c, size_t n)
{
	unsigned char *p = s;

	while (n--)
		*p++ = (unsigned char)c;
	return s;
}

void *memcpy(void *dest, const void *src, size_t n)
{
	unsigned char *d = dest;
	const unsigned char *s = src;

	while (n--)
		*d++ = *s++;
	return dest;
}

void *memmove(void *dest, const void *src, size_t n)
{
	unsigned char *d = dest;
	const unsigned char *s = src;

	if (d == s || !n)
		return dest;
	if ((__UINTPTR_TYPE__)d < (__UINTPTR_TYPE__)s) {
		while (n--)
			*d++ = *s++;
	} else {
		d += n;
		s += n;
		while (n--)
			*--d = *--s;
	}
	return dest;
}

int memcmp(const void *s1, const void *s2, size_t n)
{
	const unsigned char *a = s1;
	const unsigned char *b = s2;

	for (; n; n--, a++, b++) {
		if (*a != *b)
			return (int)*a - (int)*b;
	}
	return 0;
}

void *memchr(const void *s, int c, size_t n)
{
	const unsigned char *p = s;
	unsigned char target = (unsigned char)c;

	for (; n; n--, p++) {
		if (*p == target)
			return (void *)p;
	}
	return NULL;
}

void *memrchr(const void *s, int c, size_t n)
{
	const unsigned char *p = (const unsigned char *)s + n;
	unsigned char target = (unsigned char)c;

	while (n--) {
		if (*--p == target)
			return (void *)p;
	}
	return NULL;
}

void *memmem(const void *haystack, size_t hlen, const void *needle, size_t nlen)
{
	const unsigned char *h = haystack;
	const unsigned char *n = needle;

	if (!nlen)
		return (void *)haystack;
	if (nlen > hlen)
		return NULL;
	for (size_t i = 0; i <= hlen - nlen; i++) {
		if (h[i] == n[0] && !memcmp(h + i, n, nlen))
			return (void *)(h + i);
	}
	return NULL;
}

size_t strlen(const char *s)
{
	size_t len = 0;

	while (s[len])
		len++;
	return len;
}

size_t strnlen(const char *s, size_t maxlen)
{
	size_t len = 0;

	while (len < maxlen && s[len])
		len++;
	return len;
}

int strcmp(const char *a, const char *b)
{
	while (*a && *a == *b) {
		a++;
		b++;
	}
	return (unsigned char)*a - (unsigned char)*b;
}

int strncmp(const char *a, const char *b, size_t n)
{
	for (; n; n--, a++, b++) {
		if (*a != *b || !*a)
			return (unsigned char)*a - (unsigned char)*b;
	}
	return 0;
}

int strcasecmp(const char *a, const char *b)
{
	for (;; a++, b++) {
		int ca = tolower((unsigned char)*a);
		int cb = tolower((unsigned char)*b);

		if (ca != cb || !ca)
			return ca - cb;
	}
}

int strncasecmp(const char *a, const char *b, size_t n)
{
	for (; n; n--, a++, b++) {
		int ca = tolower((unsigned char)*a);
		int cb = tolower((unsigned char)*b);

		if (ca != cb || !ca)
			return ca - cb;
	}
	return 0;
}

char *strcpy(char *dest, const char *src)
{
	char *d = dest;

	while ((*d++ = *src++) != '\0')
		;
	return dest;
}

char *strncpy(char *dest, const char *src, size_t n)
{
	size_t i = 0;

	for (; i < n && src[i]; i++)
		dest[i] = src[i];
	for (; i < n; i++)
		dest[i] = '\0';
	return dest;
}

size_t strlcpy(char *dest, const char *src, size_t size)
{
	size_t slen = strlen(src);

	if (size) {
		size_t copy = slen >= size ? size - 1 : slen;

		memcpy(dest, src, copy);
		dest[copy] = '\0';
	}
	return slen;
}

char *strcat(char *dest, const char *src)
{
	strcpy(dest + strlen(dest), src);
	return dest;
}

char *strncat(char *dest, const char *src, size_t n)
{
	char *d = dest + strlen(dest);

	while (n-- && *src)
		*d++ = *src++;
	*d = '\0';
	return dest;
}

size_t strlcat(char *dest, const char *src, size_t size)
{
	size_t dlen = strnlen(dest, size);
	size_t slen = strlen(src);

	if (dlen == size)
		return size + slen;
	size_t space = size - dlen - 1;
	size_t copy = slen < space ? slen : space;

	memcpy(dest + dlen, src, copy);
	dest[dlen + copy] = '\0';
	return dlen + slen;
}

char *strchr(const char *s, int c)
{
	char target = (char)c;

	for (;; s++) {
		if (*s == target)
			return (char *)s;
		if (!*s)
			return NULL;
	}
}

char *strrchr(const char *s, int c)
{
	char target = (char)c;
	const char *last = NULL;

	for (;; s++) {
		if (*s == target)
			last = s;
		if (!*s)
			return (char *)last;
	}
}

char *strstr(const char *haystack, const char *needle)
{
	size_t nlen = strlen(needle);

	if (!nlen)
		return (char *)haystack;
	for (; *haystack; haystack++) {
		if (*haystack == *needle && !strncmp(haystack, needle, nlen))
			return (char *)haystack;
	}
	return NULL;
}

char *strcasestr(const char *haystack, const char *needle)
{
	size_t nlen = strlen(needle);

	if (!nlen)
		return (char *)haystack;
	int first = tolower((unsigned char)*needle);

	for (; *haystack; haystack++) {
		if (tolower((unsigned char)*haystack) == first &&
		    !strncasecmp(haystack, needle, nlen))
			return (char *)haystack;
	}
	return NULL;
}

size_t strspn(const char *s, const char *accept)
{
	size_t n = 0;

	while (s[n] && strchr(accept, (unsigned char)s[n]))
		n++;
	return n;
}

size_t strcspn(const char *s, const char *reject)
{
	size_t n = 0;

	while (s[n] && !strchr(reject, (unsigned char)s[n]))
		n++;
	return n;
}

char *strpbrk(const char *s, const char *accept)
{
	s += strcspn(s, accept);
	return *s ? (char *)s : NULL;
}

char *strtok_r(char *str, const char *delim, char **saveptr)
{
	char *p = str ? str : *saveptr;

	if (!p)
		return NULL;
	p += strspn(p, delim);
	if (!*p) {
		*saveptr = NULL;
		return NULL;
	}
	char *end = p + strcspn(p, delim);

	if (*end) {
		*end = '\0';
		*saveptr = end + 1;
	} else {
		*saveptr = NULL;
	}
	return p;
}

char *strtok(char *str, const char *delim)
{
	static char *saved;

	return strtok_r(str, delim, &saved);
}

char *strdup(const char *s)
{
	size_t len = strlen(s) + 1;
	char *copy = malloc(len);

	if (copy)
		memcpy(copy, s, len);
	return copy;
}

char *strndup(const char *s, size_t n)
{
	size_t len = strnlen(s, n);
	char *copy = malloc(len + 1);

	if (copy) {
		memcpy(copy, s, len);
		copy[len] = '\0';
	}
	return copy;
}

char *strerror(int errnum)
{
	static const char *const messages[] = {
		[0] = "Success",
		[EPERM] = "Operation not permitted",
		[ENOENT] = "No such file or directory",
		[ESRCH] = "No such process",
		[EINTR] = "Interrupted system call",
		[EIO] = "Input/output error",
		[E2BIG] = "Argument list too long",
		[ENOEXEC] = "Exec format error",
		[EBADF] = "Bad file descriptor",
		[ECHILD] = "No child processes",
		[EAGAIN] = "Resource temporarily unavailable",
		[ENOMEM] = "Cannot allocate memory",
		[EACCES] = "Permission denied",
		[EFAULT] = "Bad address",
		[EBUSY] = "Device or resource busy",
		[EEXIST] = "File exists",
		[EXDEV] = "Invalid cross-device link",
		[ENODEV] = "No such device",
		[ENOTDIR] = "Not a directory",
		[EISDIR] = "Is a directory",
		[EINVAL] = "Invalid argument",
		[EMFILE] = "Too many open files",
		[ENOTTY] = "Inappropriate ioctl for device",
		[EFBIG] = "File too large",
		[ENOSPC] = "No space left on device",
		[ESPIPE] = "Illegal seek",
		[EROFS] = "Read-only file system",
		[EMLINK] = "Too many links",
		[EPIPE] = "Broken pipe",
		[ERANGE] = "Numerical result out of range",
		[ENAMETOOLONG] = "File name too long",
		[ENOSYS] = "Function not implemented",
		[ENOTEMPTY] = "Directory not empty",
		[EOVERFLOW] = "Value too large for data type",
		[ENOTSOCK] = "Socket operation on non-socket",
		[EDESTADDRREQ] = "Destination address required",
		[EMSGSIZE] = "Message too long",
		[EPROTONOSUPPORT] = "Protocol not supported",
		[ESOCKTNOSUPPORT] = "Socket type not supported",
		[ENOTSUP] = "Operation not supported",
		[EAFNOSUPPORT] = "Address family not supported",
		[EADDRINUSE] = "Address already in use",
		[EADDRNOTAVAIL] = "Cannot assign requested address",
		[ENETDOWN] = "Network is down",
		[ENETUNREACH] = "Network is unreachable",
		[ETIMEDOUT] = "Connection timed out",
	};

	if ((unsigned int)errnum < sizeof(messages) / sizeof(messages[0]) && messages[errnum])
		return (char *)messages[errnum];
	return (char *)"Unknown error";
}
