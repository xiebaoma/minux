#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

struct minux_file {
	int fd;
	int error;
};

static FILE standard_output = { .fd = STDOUT_FILENO };
static FILE standard_error = { .fd = STDERR_FILENO };
FILE *stdout = &standard_output;
FILE *stderr = &standard_error;

static int stream_write(FILE *stream, const char *data, size_t size)
{
	if (stream->fd < 0)
		errno = EBADF;
	else if (write_all(stream->fd, data, size) == 0)
		return 0;

	stream->error = 1;
	return EOF;
}

int fputc(int c, FILE *stream)
{
	unsigned char byte = (unsigned char)c;

	if (stream_write(stream, (const char *)&byte, 1) == EOF)
		return EOF;
	return byte;
}

int putchar(int c)
{
	return fputc(c, stdout);
}

int fputs(const char *text, FILE *stream)
{
	return stream_write(stream, text, strlen(text));
}

int fflush(FILE *stream)
{
	/* 输出在每次调用时写出，没有待刷新的数据。 */
	if (stream && stream->fd < 0) {
		errno = EBADF;
		return EOF;
	}
	return 0;
}

int ferror(FILE *stream)
{
	return stream->error;
}

int fclose(FILE *stream)
{
	int fd = stream->fd;

	stream->fd = -1;
	return close(fd) < 0 ? EOF : 0;
}

static char *format_unsigned(char *end, size_t value)
{
	do {
		*--end = '0' + value % 10;
		value /= 10;
	} while (value);
	return end;
}

int vfprintf(FILE *stream, const char *format, va_list args)
{
	int written = 0;

	while (*format) {
		char digits[3 * sizeof(size_t)];
		char *end = digits + sizeof(digits);
		const char *text = format;
		size_t size;

		if (*format != '%') {
			do {
				format++;
			} while (*format && *format != '%');
			size = format - text;
		} else if (*++format == '%') {
			format++;
			size = 1;
		} else if (*format == 's') {
			format++;
			text = va_arg(args, const char *);
			size = strlen(text);
		} else {
			size_t value;

			if (*format == 'u') {
				format++;
				value = va_arg(args, unsigned int);
			} else if (*format == 'z' && format[1] == 'u') {
				format += 2;
				value = va_arg(args, size_t);
			} else {
				errno = EINVAL;
				return EOF;
			}
			text = format_unsigned(end, value);
			size = end - text;
		}

		if (size > (size_t)(__INT_MAX__ - written)) {
			errno = EOVERFLOW;
			return EOF;
		}
		if (stream_write(stream, text, size) == EOF)
			return EOF;
		written += (int)size;
	}
	return written;
}

int fprintf(FILE *stream, const char *format, ...)
{
	va_list args;

	va_start(args, format);
	int written = vfprintf(stream, format, args);
	va_end(args);
	return written;
}

int printf(const char *format, ...)
{
	va_list args;

	va_start(args, format);
	int written = vfprintf(stdout, format, args);
	va_end(args);
	return written;
}

void perror(const char *prefix)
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
		[ENOTSUP] = "Operation not supported",
		[ETIMEDOUT] = "Connection timed out",
	};
	int saved_errno = errno;
	const char *message = NULL;

	if ((unsigned int)saved_errno < sizeof(messages) / sizeof(messages[0]))
		message = messages[saved_errno];
	if (prefix && *prefix)
		fprintf(stderr, "%s: ", prefix);
	fprintf(stderr, "%s\n", message ? message : "Unknown error");
	errno = saved_errno;
}
