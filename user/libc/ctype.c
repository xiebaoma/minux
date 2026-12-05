#include <ctype.h>

int isascii(int c)
{
	return (unsigned int)c <= 0x7fU;
}

int iscntrl(int c)
{
	return (unsigned int)c < 0x20U || c == 0x7f;
}

int isblank(int c)
{
	return c == ' ' || c == '\t';
}

int isspace(int c)
{
	return c == ' ' || (unsigned int)(c - '\t') < 5U;
}

int isdigit(int c)
{
	return (unsigned int)(c - '0') < 10U;
}

int islower(int c)
{
	return (unsigned int)(c - 'a') < 26U;
}

int isupper(int c)
{
	return (unsigned int)(c - 'A') < 26U;
}

int isalpha(int c)
{
	return ((unsigned int)c | 32U) - 'a' < 26U;
}

int isalnum(int c)
{
	return isalpha(c) || isdigit(c);
}

int isxdigit(int c)
{
	return isdigit(c) || ((unsigned int)c | 32U) - 'a' < 6U;
}

int isgraph(int c)
{
	return (unsigned int)(c - 0x21) < 0x5eU;
}

int isprint(int c)
{
	return (unsigned int)(c - 0x20) < 0x5fU;
}

int ispunct(int c)
{
	return isgraph(c) && !isalnum(c);
}

int tolower(int c)
{
	return isupper(c) ? (c | 32) : c;
}

int toupper(int c)
{
	return islower(c) ? (c & ~32) : c;
}
