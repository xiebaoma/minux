#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define FILE_READ       0x0001U
#define FILE_WRITE      0x0002U
#define FILE_APPEND     0x0004U
#define FILE_EOF        0x0008U
#define FILE_ERR        0x0010U
#define FILE_NBF        0x0020U
#define FILE_LBF        0x0040U
#define FILE_BUF_INIT   0x0080U
#define FILE_OWN_BUF    0x0100U
#define FILE_STATIC     0x0200U
#define FILE_LAST_READ  0x0400U
#define FILE_LAST_WRITE 0x0800U

struct minux_file {
	int fd;
	unsigned int flags;
	unsigned char *buf;
	size_t cap;
	size_t rpos;
	size_t rlen;
	size_t wlen;
	int unget;
	FILE *prev;
	FILE *next;
};

static unsigned char stdin_buf[BUFSIZ];
static unsigned char stdout_buf[BUFSIZ];

static FILE standard_input;
static FILE standard_output;
static FILE standard_error;

static FILE standard_input = {
	.fd = STDIN_FILENO,
	.flags = FILE_READ | FILE_STATIC | FILE_BUF_INIT,
	.buf = stdin_buf,
	.cap = sizeof(stdin_buf),
	.unget = -1,
	.next = &standard_output,
};

static FILE standard_output = {
	.fd = STDOUT_FILENO,
	.flags = FILE_WRITE | FILE_STATIC,
	.buf = stdout_buf,
	.cap = sizeof(stdout_buf),
	.unget = -1,
	.prev = &standard_input,
	.next = &standard_error,
};

static FILE standard_error = {
	.fd = STDERR_FILENO,
	.flags = FILE_WRITE | FILE_NBF | FILE_STATIC | FILE_BUF_INIT,
	.unget = -1,
	.prev = &standard_output,
};

FILE *stdin = &standard_input;
FILE *stdout = &standard_output;
FILE *stderr = &standard_error;

static FILE *open_streams = &standard_input;

static void stream_link(FILE *s)
{
	s->prev = NULL;
	s->next = open_streams;
	if (open_streams)
		open_streams->prev = s;
	open_streams = s;
}

static void stream_unlink(FILE *s)
{
	if (s->prev)
		s->prev->next = s->next;
	else
		open_streams = s->next;
	if (s->next)
		s->next->prev = s->prev;
	s->prev = NULL;
	s->next = NULL;
}

static void stream_init_buffering(FILE *s)
{
	if (s->flags & FILE_BUF_INIT)
		return;
	s->flags |= FILE_BUF_INIT;
	if (!(s->flags & (FILE_NBF | FILE_LBF)) && (s->flags & FILE_WRITE) && s->fd >= 0) {
		int saved = errno;

		if (isatty(s->fd))
			s->flags |= FILE_LBF;
		errno = saved;
	}
}

static size_t unread_bytes(const FILE *s)
{
	return (s->rlen - s->rpos) + (s->unget >= 0 ? 1U : 0U);
}

static int flush_write_buf(FILE *s)
{
	if (!s->wlen)
		return 0;
	size_t n = s->wlen;
	s->wlen = 0;
	s->flags &= ~FILE_LAST_WRITE;
	if (s->fd < 0) {
		errno = EBADF;
		s->flags |= FILE_ERR;
		return EOF;
	}
	if (write_all(s->fd, s->buf, n) < 0) {
		s->flags |= FILE_ERR;
		return EOF;
	}
	return 0;
}

/* 切换写模式或刷新输入流时，把内核偏移量回退到未消费的已读字节起点。 */
static void discard_read_buf(FILE *s)
{
	size_t unread = unread_bytes(s);

	if (unread && s->fd >= 0) {
		int saved = errno;

		(void)lseek(s->fd, -(off_t)unread, SEEK_CUR);
		errno = saved;
	}
	s->rpos = 0;
	s->rlen = 0;
	s->unget = -1;
	s->flags &= ~FILE_LAST_READ;
}

static int parse_mode(const char *mode, int *open_flags, unsigned int *stream_flags)
{
	int oflags = 0;
	unsigned int sflags = 0;
	int plus = 0;

	if (!mode || !mode[0]) {
		errno = EINVAL;
		return -1;
	}
	for (const char *p = mode + 1; *p; p++) {
		if (*p == '+')
			plus = 1;
		else if (*p == 'b' || *p == 'e')
			continue;
		else {
			errno = EINVAL;
			return -1;
		}
	}

	switch (mode[0]) {
	case 'r':
		oflags = plus ? O_RDWR : O_RDONLY;
		sflags = plus ? (FILE_READ | FILE_WRITE) : FILE_READ;
		break;
	case 'w':
		oflags = (plus ? O_RDWR : O_WRONLY) | O_CREAT | O_TRUNC;
		sflags = plus ? (FILE_READ | FILE_WRITE) : FILE_WRITE;
		break;
	case 'a':
		oflags = (plus ? O_RDWR : O_WRONLY) | O_CREAT | O_APPEND;
		sflags = (plus ? (FILE_READ | FILE_WRITE) : FILE_WRITE) | FILE_APPEND;
		break;
	default:
		errno = EINVAL;
		return -1;
	}
	*open_flags = oflags;
	*stream_flags = sflags;
	return 0;
}

FILE *fdopen(int fd, const char *mode)
{
	int oflags;
	unsigned int sflags;

	if (fd < 0) {
		errno = EBADF;
		return NULL;
	}
	if (parse_mode(mode, &oflags, &sflags) < 0)
		return NULL;
	FILE *s = malloc(sizeof(*s));
	unsigned char *buf = malloc(BUFSIZ);

	if (!s || !buf) {
		free(buf);
		free(s);
		errno = ENOMEM;
		return NULL;
	}
	*s = (FILE){
		.fd = fd,
		.flags = sflags | FILE_OWN_BUF,
		.buf = buf,
		.cap = BUFSIZ,
		.unget = -1,
	};
	stream_link(s);
	return s;
}

FILE *fopen(const char *path, const char *mode)
{
	int oflags;
	unsigned int sflags;

	if (!path) {
		errno = EINVAL;
		return NULL;
	}
	if (parse_mode(mode, &oflags, &sflags) < 0)
		return NULL;
	int fd = open(path, oflags, 0666);

	if (fd < 0)
		return NULL;
	FILE *s = fdopen(fd, mode);

	if (!s) {
		int saved = errno;

		close(fd);
		errno = saved;
	}
	return s;
}

FILE *freopen(const char *path, const char *mode, FILE *stream)
{
	int oflags;
	unsigned int sflags;

	if (!stream || !path) {
		errno = EINVAL;
		return NULL;
	}
	(void)flush_write_buf(stream);
	if (stream->fd >= 0) {
		close(stream->fd);
		stream->fd = -1;
	}
	stream->rpos = 0;
	stream->rlen = 0;
	stream->wlen = 0;
	stream->unget = -1;
	if (parse_mode(mode, &oflags, &sflags) < 0)
		return NULL;
	int fd = open(path, oflags, 0666);

	if (fd < 0)
		return NULL;
	stream->fd = fd;
	stream->flags = (stream->flags & (FILE_STATIC | FILE_OWN_BUF)) | sflags;
	if (!stream->buf) {
		unsigned char *buf = malloc(BUFSIZ);

		if (buf) {
			stream->buf = buf;
			stream->cap = BUFSIZ;
			stream->flags |= FILE_OWN_BUF;
		} else {
			stream->flags |= FILE_NBF | FILE_BUF_INIT;
		}
	}
	return stream;
}

int fileno(FILE *stream)
{
	if (!stream || stream->fd < 0) {
		errno = EBADF;
		return -1;
	}
	return stream->fd;
}

int setvbuf(FILE *stream, char *buf, int mode, size_t size)
{
	if (!stream) {
		errno = EINVAL;
		return -1;
	}
	if (mode != _IOFBF && mode != _IOLBF && mode != _IONBF) {
		errno = EINVAL;
		return -1;
	}
	if (flush_write_buf(stream) == EOF)
		return -1;
	discard_read_buf(stream);
	if (mode == _IONBF) {
		if (stream->flags & FILE_OWN_BUF)
			free(stream->buf);
		stream->buf = NULL;
		stream->cap = 0;
		stream->flags = (stream->flags & ~(FILE_LBF | FILE_OWN_BUF)) |
				FILE_NBF | FILE_BUF_INIT;
		return 0;
	}
	if (buf && size > 0) {
		if (stream->flags & FILE_OWN_BUF)
			free(stream->buf);
		stream->buf = (unsigned char *)buf;
		stream->cap = size;
		stream->flags &= ~FILE_OWN_BUF;
	} else {
		size_t cap = size ? size : BUFSIZ;
		unsigned char *nbuf = malloc(cap);

		if (!nbuf) {
			errno = ENOMEM;
			return -1;
		}
		if (stream->flags & FILE_OWN_BUF)
			free(stream->buf);
		stream->buf = nbuf;
		stream->cap = cap;
		stream->flags |= FILE_OWN_BUF;
	}
	stream->flags = (stream->flags & ~(FILE_NBF | FILE_LBF)) |
			(mode == _IOLBF ? FILE_LBF : 0U) | FILE_BUF_INIT;
	return 0;
}

void setbuf(FILE *stream, char *buf)
{
	(void)setvbuf(stream, buf, buf ? _IOFBF : _IONBF, BUFSIZ);
}

int fflush(FILE *stream)
{
	if (!stream) {
		int ret = 0;

		for (FILE *s = open_streams; s; s = s->next) {
			if (s->wlen && flush_write_buf(s) == EOF)
				ret = EOF;
		}
		return ret;
	}
	if (stream->fd < 0) {
		errno = EBADF;
		return EOF;
	}
	if (stream->wlen)
		return flush_write_buf(stream);
	if (unread_bytes(stream))
		discard_read_buf(stream);
	return 0;
}

int fclose(FILE *stream)
{
	if (!stream) {
		errno = EBADF;
		return EOF;
	}
	int err = flush_write_buf(stream);
	int fd = stream->fd;

	stream->fd = -1;
	stream->rpos = 0;
	stream->rlen = 0;
	stream->wlen = 0;
	stream->unget = -1;
	if (fd >= 0 && close(fd) < 0)
		err = EOF;
	if (stream->flags & FILE_OWN_BUF) {
		free(stream->buf);
		stream->buf = NULL;
		stream->cap = 0;
		stream->flags &= ~FILE_OWN_BUF;
	}
	if (!(stream->flags & FILE_STATIC)) {
		stream_unlink(stream);
		free(stream);
	}
	return err ? EOF : 0;
}

static ssize_t read_retry(int fd, void *buf, size_t count)
{
	for (;;) {
		ssize_t n = read(fd, buf, count);

		if (n < 0 && errno == EINTR)
			continue;
		return n;
	}
}

static int prepare_read(FILE *s)
{
	if (!s || s->fd < 0 || !(s->flags & FILE_READ)) {
		errno = EBADF;
		if (s)
			s->flags |= FILE_ERR;
		return -1;
	}
	if (s == stdin && (stdout->flags & FILE_LBF) && stdout->wlen)
		(void)flush_write_buf(stdout);
	if (s->wlen && flush_write_buf(s) == EOF)
		return -1;
	s->flags = (s->flags & ~FILE_LAST_WRITE) | FILE_LAST_READ;
	return 0;
}

static int refill_read_buf(FILE *s)
{
	ssize_t n = read_retry(s->fd, s->buf, s->cap);

	if (n < 0) {
		s->flags |= FILE_ERR;
		return -1;
	}
	if (n == 0) {
		s->flags |= FILE_EOF;
		return 0;
	}
	s->rpos = 0;
	s->rlen = (size_t)n;
	return 1;
}

int fgetc(FILE *stream)
{
	if (prepare_read(stream) < 0)
		return EOF;
	if (stream->unget >= 0) {
		int c = stream->unget;

		stream->unget = -1;
		return c;
	}
	if (stream->rpos < stream->rlen)
		return stream->buf[stream->rpos++];
	if ((stream->flags & FILE_NBF) || !stream->buf) {
		unsigned char c;
		ssize_t n = read_retry(stream->fd, &c, 1);

		if (n < 0) {
			stream->flags |= FILE_ERR;
			return EOF;
		}
		if (n == 0) {
			stream->flags |= FILE_EOF;
			return EOF;
		}
		return c;
	}
	if (refill_read_buf(stream) <= 0)
		return EOF;
	return stream->buf[stream->rpos++];
}

int getc(FILE *stream)
{
	return fgetc(stream);
}

int getchar(void)
{
	return fgetc(stdin);
}

int ungetc(int c, FILE *stream)
{
	if (c == EOF || !stream || !(stream->flags & FILE_READ))
		return EOF;
	if (stream->wlen && flush_write_buf(stream) == EOF)
		return EOF;
	if (stream->buf && stream->rpos > 0) {
		stream->buf[--stream->rpos] = (unsigned char)c;
	} else if (stream->unget < 0) {
		stream->unget = (unsigned char)c;
	} else {
		return EOF;
	}
	stream->flags &= ~FILE_EOF;
	return (unsigned char)c;
}

size_t fread(void *ptr, size_t size, size_t nmemb, FILE *stream)
{
	if (!size || !nmemb)
		return 0;
	if (size > SIZE_MAX / nmemb) {
		errno = EOVERFLOW;
		if (stream)
			stream->flags |= FILE_ERR;
		return 0;
	}
	if (prepare_read(stream) < 0)
		return 0;

	unsigned char *dst = ptr;
	size_t total = size * nmemb;
	size_t done = 0;

	if (stream->unget >= 0) {
		dst[done++] = (unsigned char)stream->unget;
		stream->unget = -1;
	}
	while (done < total) {
		if (stream->rpos < stream->rlen) {
			size_t avail = stream->rlen - stream->rpos;
			size_t take = total - done;

			if (take > avail)
				take = avail;
			memcpy(dst + done, stream->buf + stream->rpos, take);
			stream->rpos += take;
			done += take;
			continue;
		}
		size_t rem = total - done;

		if ((stream->flags & FILE_NBF) || !stream->buf || rem >= stream->cap) {
			ssize_t n = read_retry(stream->fd, dst + done, rem);

			if (n < 0) {
				stream->flags |= FILE_ERR;
				break;
			}
			if (n == 0) {
				stream->flags |= FILE_EOF;
				break;
			}
			done += (size_t)n;
			continue;
		}
		if (refill_read_buf(stream) <= 0)
			break;
	}
	return done / size;
}

char *fgets(char *s, int size, FILE *stream)
{
	if (!s || size <= 0)
		return NULL;
	if (prepare_read(stream) < 0)
		return NULL;

	size_t limit = (size_t)(size - 1);
	size_t pos = 0;

	while (pos < limit) {
		int c = fgetc(stream);

		if (c == EOF) {
			if (!pos || (stream->flags & FILE_ERR))
				return NULL;
			break;
		}
		s[pos++] = (char)c;
		if (c == '\n')
			break;
	}
	s[pos] = '\0';
	return s;
}

ssize_t getdelim(char **lineptr, size_t *n, int delim, FILE *stream)
{
	if (!lineptr || !n || !stream) {
		errno = EINVAL;
		return -1;
	}
	if (prepare_read(stream) < 0)
		return -1;

	size_t cap = *lineptr ? *n : 0;
	char *buf = *lineptr;
	size_t len = 0;

	for (;;) {
		if (stream->unget >= 0) {
			if (len + 2 > cap) {
				size_t ncap = cap ? cap * 2 : 128;
				char *nbuf = realloc(buf, ncap);

				if (!nbuf) {
					errno = ENOMEM;
					stream->flags |= FILE_ERR;
					return -1;
				}
				buf = nbuf;
				cap = ncap;
				*lineptr = buf;
				*n = cap;
			}
			int c = stream->unget;

			stream->unget = -1;
			buf[len++] = (char)c;
			if (c == (unsigned char)delim)
				break;
			continue;
		}
		if (stream->rpos == stream->rlen) {
			if ((stream->flags & FILE_NBF) || !stream->buf) {
				int c = fgetc(stream);

				if (c == EOF) {
					if (!len || (stream->flags & FILE_ERR))
						return -1;
					break;
				}
				if (len + 2 > cap) {
					size_t ncap = cap ? cap * 2 : 128;
					char *nbuf = realloc(buf, ncap);

					if (!nbuf) {
						errno = ENOMEM;
						stream->flags |= FILE_ERR;
						return -1;
					}
					buf = nbuf;
					cap = ncap;
					*lineptr = buf;
					*n = cap;
				}
				buf[len++] = (char)c;
				if (c == (unsigned char)delim)
					break;
				continue;
			}
			int rc = refill_read_buf(stream);

			if (rc < 0)
				return -1;
			if (rc == 0) {
				if (!len)
					return -1;
				break;
			}
		}

		unsigned char *start = stream->buf + stream->rpos;
		size_t avail = stream->rlen - stream->rpos;
		unsigned char *hit = memchr(start, delim, avail);
		size_t chunk = hit ? (size_t)(hit - start) + 1U : avail;

		if (chunk > (size_t)SSIZE_MAX - len - 1U) {
			errno = EOVERFLOW;
			stream->flags |= FILE_ERR;
			return -1;
		}
		if (len + chunk + 1U > cap) {
			size_t ncap = cap ? cap : 128;

			while (ncap < len + chunk + 1U) {
				if (ncap > SIZE_MAX / 2) {
					ncap = len + chunk + 1U;
					break;
				}
				ncap *= 2;
			}
			char *nbuf = realloc(buf, ncap);

			if (!nbuf) {
				errno = ENOMEM;
				stream->flags |= FILE_ERR;
				return -1;
			}
			buf = nbuf;
			cap = ncap;
			*lineptr = buf;
			*n = cap;
		}
		memcpy(buf + len, start, chunk);
		stream->rpos += chunk;
		len += chunk;
		if (hit)
			break;
	}
	buf[len] = '\0';
	return (ssize_t)len;
}

ssize_t getline(char **lineptr, size_t *n, FILE *stream)
{
	return getdelim(lineptr, n, '\n', stream);
}

static int stream_write_bytes(FILE *s, const char *data, size_t size)
{
	if (!s || s->fd < 0 || !(s->flags & FILE_WRITE)) {
		errno = EBADF;
		if (s)
			s->flags |= FILE_ERR;
		return EOF;
	}
	if (!size)
		return 0;
	if (unread_bytes(s))
		discard_read_buf(s);
	stream_init_buffering(s);
	s->flags = (s->flags & ~FILE_LAST_READ) | FILE_LAST_WRITE;

	if ((s->flags & FILE_NBF) || !s->buf) {
		if (write_all(s->fd, data, size) < 0) {
			s->flags |= FILE_ERR;
			return EOF;
		}
		return 0;
	}

	if (s->flags & FILE_LBF) {
		const char *nl = memrchr(data, '\n', size);

		if (nl) {
			size_t prefix = (size_t)(nl - data) + 1U;

			if (s->wlen + prefix <= s->cap) {
				memcpy(s->buf + s->wlen, data, prefix);
				s->wlen += prefix;
				if (flush_write_buf(s) == EOF)
					return EOF;
			} else {
				if (flush_write_buf(s) == EOF)
					return EOF;
				if (write_all(s->fd, data, prefix) < 0) {
					s->flags |= FILE_ERR;
					return EOF;
				}
			}
			data += prefix;
			size -= prefix;
			if (!size)
				return 0;
		}
	}

	if (s->wlen + size < s->cap) {
		memcpy(s->buf + s->wlen, data, size);
		s->wlen += size;
		return 0;
	}
	if (s->wlen) {
		size_t space = s->cap - s->wlen;

		if (size >= space) {
			memcpy(s->buf + s->wlen, data, space);
			s->wlen += space;
			data += space;
			size -= space;
			if (flush_write_buf(s) == EOF)
				return EOF;
		}
	}
	if (size >= s->cap) {
		if (write_all(s->fd, data, size) < 0) {
			s->flags |= FILE_ERR;
			return EOF;
		}
		return 0;
	}
	if (size) {
		memcpy(s->buf, data, size);
		s->wlen = size;
	}
	return 0;
}

size_t fwrite(const void *ptr, size_t size, size_t nmemb, FILE *stream)
{
	if (!size || !nmemb)
		return 0;
	if (size > SIZE_MAX / nmemb) {
		errno = EOVERFLOW;
		if (stream)
			stream->flags |= FILE_ERR;
		return 0;
	}
	if (stream_write_bytes(stream, ptr, size * nmemb) == EOF)
		return 0;
	return nmemb;
}

int fputc(int c, FILE *stream)
{
	unsigned char byte = (unsigned char)c;

	if (stream_write_bytes(stream, (const char *)&byte, 1) == EOF)
		return EOF;
	return byte;
}

int putc(int c, FILE *stream)
{
	return fputc(c, stream);
}

int putchar(int c)
{
	return fputc(c, stdout);
}

int fputs(const char *text, FILE *stream)
{
	return stream_write_bytes(stream, text, strlen(text));
}

int puts(const char *text)
{
	if (fputs(text, stdout) == EOF || fputc('\n', stdout) == EOF)
		return EOF;
	return 0;
}

int fseeko(FILE *stream, off_t offset, int whence)
{
	if (!stream || stream->fd < 0) {
		errno = EBADF;
		return -1;
	}
	if (whence != SEEK_SET && whence != SEEK_CUR && whence != SEEK_END) {
		errno = EINVAL;
		return -1;
	}
	if (stream->wlen && flush_write_buf(stream) == EOF)
		return -1;
	if (whence == SEEK_CUR)
		offset -= (off_t)unread_bytes(stream);
	if (lseek(stream->fd, offset, whence) < 0)
		return -1;
	stream->rpos = 0;
	stream->rlen = 0;
	stream->unget = -1;
	stream->flags &= ~(FILE_EOF | FILE_LAST_READ | FILE_LAST_WRITE);
	return 0;
}

int fseek(FILE *stream, long offset, int whence)
{
	return fseeko(stream, (off_t)offset, whence);
}

off_t ftello(FILE *stream)
{
	if (!stream || stream->fd < 0) {
		errno = EBADF;
		return -1;
	}
	if ((stream->flags & FILE_APPEND) && stream->wlen) {
		off_t end = lseek(stream->fd, 0, SEEK_END);

		return end < 0 ? -1 : end + (off_t)stream->wlen;
	}
	off_t pos = lseek(stream->fd, 0, SEEK_CUR);

	if (pos < 0)
		return -1;
	if (stream->wlen)
		return pos + (off_t)stream->wlen;
	return pos - (off_t)unread_bytes(stream);
}

long ftell(FILE *stream)
{
	return (long)ftello(stream);
}

void rewind(FILE *stream)
{
	if (!stream)
		return;
	(void)fseeko(stream, 0, SEEK_SET);
	stream->flags &= ~FILE_ERR;
}

int feof(FILE *stream)
{
	return stream && (stream->flags & FILE_EOF) != 0;
}

int ferror(FILE *stream)
{
	return stream && (stream->flags & FILE_ERR) != 0;
}

void clearerr(FILE *stream)
{
	if (stream)
		stream->flags &= ~(FILE_EOF | FILE_ERR);
}

/* ==================== 格式化输出引擎 ==================== */

struct fmt_sink {
	int (*emit)(struct fmt_sink *sink, const char *data, size_t len);
	FILE *stream;
	int fd;
	char *dst;
	size_t cap;
	size_t pos;
	int total;
	int failed;
};

static int sink_emit_file(struct fmt_sink *sink, const char *data, size_t len)
{
	if (stream_write_bytes(sink->stream, data, len) == EOF) {
		sink->failed = 1;
		return -1;
	}
	return 0;
}

static int sink_emit_fd(struct fmt_sink *sink, const char *data, size_t len)
{
	if (write_all(sink->fd, data, len) < 0) {
		sink->failed = 1;
		return -1;
	}
	return 0;
}

static int sink_emit_buf(struct fmt_sink *sink, const char *data, size_t len)
{
	if (sink->dst && sink->cap > 1 && sink->pos < sink->cap - 1) {
		size_t avail = (sink->cap - 1) - sink->pos;
		size_t copy = len < avail ? len : avail;

		memcpy(sink->dst + sink->pos, data, copy);
		sink->pos += copy;
	}
	return 0;
}

static int sink_put(struct fmt_sink *sink, const char *data, size_t len)
{
	if (!len)
		return 0;
	if (len > (size_t)(INT_MAX - sink->total)) {
		errno = EOVERFLOW;
		sink->failed = 1;
		return -1;
	}
	if (sink->emit(sink, data, len) < 0)
		return -1;
	sink->total += (int)len;
	return 0;
}

static int sink_pad(struct fmt_sink *sink, char ch, int count)
{
	char buf[32];

	if (count <= 0)
		return 0;
	memset(buf, ch, sizeof(buf));
	while (count > 0) {
		int chunk = count > (int)sizeof(buf) ? (int)sizeof(buf) : count;

		if (sink_put(sink, buf, (size_t)chunk) < 0)
			return -1;
		count -= chunk;
	}
	return 0;
}

enum fmt_len {
	LEN_NONE,
	LEN_HH,
	LEN_H,
	LEN_L,
	LEN_LL,
	LEN_Z,
	LEN_J,
	LEN_T,
};

#define FMT_LEFT  0x01U
#define FMT_PLUS  0x02U
#define FMT_SPACE 0x04U
#define FMT_ALT   0x08U
#define FMT_ZERO  0x10U

static char *format_uint(char *end, unsigned long long value, unsigned int base, int upper)
{
	const char *alphabet = upper ? "0123456789ABCDEF" : "0123456789abcdef";

	do {
		*--end = alphabet[value % base];
		value /= base;
	} while (value);
	return end;
}

static long long read_signed_arg(va_list *ap, enum fmt_len len)
{
	switch (len) {
	case LEN_HH:
		return (signed char)va_arg(*ap, int);
	case LEN_H:
		return (short)va_arg(*ap, int);
	case LEN_L:
		return va_arg(*ap, long);
	case LEN_LL:
		return va_arg(*ap, long long);
	case LEN_Z:
		return (long long)va_arg(*ap, ssize_t);
	case LEN_J:
		return (long long)va_arg(*ap, intmax_t);
	case LEN_T:
		return (long long)va_arg(*ap, ptrdiff_t);
	case LEN_NONE:
	default:
		return va_arg(*ap, int);
	}
}

static unsigned long long read_unsigned_arg(va_list *ap, enum fmt_len len)
{
	switch (len) {
	case LEN_HH:
		return (unsigned char)va_arg(*ap, unsigned int);
	case LEN_H:
		return (unsigned short)va_arg(*ap, unsigned int);
	case LEN_L:
		return va_arg(*ap, unsigned long);
	case LEN_LL:
		return va_arg(*ap, unsigned long long);
	case LEN_Z:
		return (unsigned long long)va_arg(*ap, size_t);
	case LEN_J:
		return (unsigned long long)va_arg(*ap, uintmax_t);
	case LEN_T:
		return (unsigned long long)va_arg(*ap, size_t);
	case LEN_NONE:
	default:
		return va_arg(*ap, unsigned int);
	}
}

static int format_vprintf(struct fmt_sink *sink, const char *fmt, va_list ap)
{
	va_list args;

	va_copy(args, ap);
	while (*fmt) {
		if (*fmt != '%') {
			const char *start = fmt;

			while (*fmt && *fmt != '%')
				fmt++;
			if (sink_put(sink, start, (size_t)(fmt - start)) < 0)
				goto fail;
			continue;
		}
		fmt++;
		if (*fmt == '%') {
			if (sink_put(sink, "%", 1) < 0)
				goto fail;
			fmt++;
			continue;
		}

		unsigned int flags = 0;

		for (;; fmt++) {
			if (*fmt == '-')
				flags |= FMT_LEFT;
			else if (*fmt == '+')
				flags |= FMT_PLUS;
			else if (*fmt == ' ')
				flags |= FMT_SPACE;
			else if (*fmt == '#')
				flags |= FMT_ALT;
			else if (*fmt == '0')
				flags |= FMT_ZERO;
			else
				break;
		}

		int width = 0;

		if (*fmt == '*') {
			width = va_arg(args, int);
			if (width < 0) {
				flags |= FMT_LEFT;
				width = width == INT_MIN ? INT_MAX : -width;
			}
			fmt++;
		} else {
			while (*fmt >= '0' && *fmt <= '9') {
				if (width < INT_MAX / 10)
					width = width * 10 + (*fmt - '0');
				fmt++;
			}
		}

		int has_prec = 0;
		int prec = 0;

		if (*fmt == '.') {
			fmt++;
			has_prec = 1;
			if (*fmt == '*') {
				prec = va_arg(args, int);
				if (prec < 0) {
					has_prec = 0;
					prec = 0;
				}
				fmt++;
			} else {
				while (*fmt >= '0' && *fmt <= '9') {
					if (prec < INT_MAX / 10)
						prec = prec * 10 + (*fmt - '0');
					fmt++;
				}
			}
		}

		enum fmt_len len = LEN_NONE;

		if (*fmt == 'h') {
			fmt++;
			if (*fmt == 'h') {
				len = LEN_HH;
				fmt++;
			} else {
				len = LEN_H;
			}
		} else if (*fmt == 'l') {
			fmt++;
			if (*fmt == 'l') {
				len = LEN_LL;
				fmt++;
			} else {
				len = LEN_L;
			}
		} else if (*fmt == 'z') {
			len = LEN_Z;
			fmt++;
		} else if (*fmt == 'j') {
			len = LEN_J;
			fmt++;
		} else if (*fmt == 't') {
			len = LEN_T;
			fmt++;
		}

		char spec = *fmt++;

		if (spec == 'c') {
			char ch = (char)va_arg(args, int);
			int pad = width > 1 ? width - 1 : 0;

			if (!(flags & FMT_LEFT) && sink_pad(sink, ' ', pad) < 0)
				goto fail;
			if (sink_put(sink, &ch, 1) < 0)
				goto fail;
			if ((flags & FMT_LEFT) && sink_pad(sink, ' ', pad) < 0)
				goto fail;
			continue;
		}
		if (spec == 's') {
			const char *str = va_arg(args, const char *);

			if (!str)
				str = "(null)";
			size_t slen = has_prec ? strnlen(str, (size_t)prec) : strlen(str);
			int pad = (size_t)width > slen ? width - (int)slen : 0;

			if (!(flags & FMT_LEFT) && sink_pad(sink, ' ', pad) < 0)
				goto fail;
			if (sink_put(sink, str, slen) < 0)
				goto fail;
			if ((flags & FMT_LEFT) && sink_pad(sink, ' ', pad) < 0)
				goto fail;
			continue;
		}

		char digits[32];
		char *end = digits + sizeof(digits);
		char *num_start;
		char prefix[3];
		size_t prefix_len = 0;
		unsigned int base = 10;
		int upper = 0;
		unsigned long long uval = 0;

		if (spec == 'd' || spec == 'i') {
			long long sval = read_signed_arg(&args, len);

			if (sval < 0) {
				prefix[prefix_len++] = '-';
				uval = (unsigned long long)(-(sval + 1)) + 1ULL;
			} else {
				uval = (unsigned long long)sval;
				if (flags & FMT_PLUS)
					prefix[prefix_len++] = '+';
				else if (flags & FMT_SPACE)
					prefix[prefix_len++] = ' ';
			}
		} else if (spec == 'u' || spec == 'o' || spec == 'x' || spec == 'X') {
			uval = read_unsigned_arg(&args, len);
			if (spec == 'o') {
				base = 8;
			} else if (spec == 'x' || spec == 'X') {
				base = 16;
				upper = spec == 'X';
				if ((flags & FMT_ALT) && uval != 0) {
					prefix[prefix_len++] = '0';
					prefix[prefix_len++] = upper ? 'X' : 'x';
				}
			}
		} else if (spec == 'p') {
			uval = (uintptr_t)va_arg(args, void *);
			base = 16;
			prefix[prefix_len++] = '0';
			prefix[prefix_len++] = 'x';
		} else {
			errno = EINVAL;
			goto fail;
		}

		if (has_prec && prec == 0 && uval == 0) {
			num_start = end;
		} else {
			num_start = format_uint(end, uval, base, upper);
		}
		size_t num_len = (size_t)(end - num_start);
		int zero_pad = 0;

		if (spec == 'o' && (flags & FMT_ALT) && (num_len == 0 || *num_start != '0'))
			prefix[prefix_len++] = '0';
		if (has_prec && (size_t)prec > num_len)
			zero_pad = prec - (int)num_len;

		int content_len = (int)prefix_len + zero_pad + (int)num_len;
		int pad = width > content_len ? width - content_len : 0;

		if (!has_prec && (flags & FMT_ZERO) && !(flags & FMT_LEFT)) {
			zero_pad += pad;
			pad = 0;
		}
		if (!(flags & FMT_LEFT) && sink_pad(sink, ' ', pad) < 0)
			goto fail;
		if (sink_put(sink, prefix, prefix_len) < 0)
			goto fail;
		if (sink_pad(sink, '0', zero_pad) < 0)
			goto fail;
		if (sink_put(sink, num_start, num_len) < 0)
			goto fail;
		if ((flags & FMT_LEFT) && sink_pad(sink, ' ', pad) < 0)
			goto fail;
	}
	va_end(args);
	return sink->total;

fail:
	va_end(args);
	return EOF;
}

int vfprintf(FILE *stream, const char *format, va_list args)
{
	struct fmt_sink sink = {
		.emit = sink_emit_file,
		.stream = stream,
	};

	return format_vprintf(&sink, format, args);
}

int fprintf(FILE *stream, const char *format, ...)
{
	va_list args;

	va_start(args, format);
	int written = vfprintf(stream, format, args);
	va_end(args);
	return written;
}

int vprintf(const char *format, va_list args)
{
	return vfprintf(stdout, format, args);
}

int printf(const char *format, ...)
{
	va_list args;

	va_start(args, format);
	int written = vfprintf(stdout, format, args);
	va_end(args);
	return written;
}

int vsnprintf(char *dst, size_t size, const char *format, va_list args)
{
	struct fmt_sink sink = {
		.emit = sink_emit_buf,
		.dst = dst,
		.cap = size,
	};
	int written = format_vprintf(&sink, format, args);

	if (dst && size > 0)
		dst[sink.pos] = '\0';
	return written;
}

int snprintf(char *dst, size_t size, const char *format, ...)
{
	va_list args;

	va_start(args, format);
	int written = vsnprintf(dst, size, format, args);
	va_end(args);
	return written;
}

int vsprintf(char *dst, const char *format, va_list args)
{
	return vsnprintf(dst, SIZE_MAX, format, args);
}

int sprintf(char *dst, const char *format, ...)
{
	va_list args;

	va_start(args, format);
	int written = vsnprintf(dst, SIZE_MAX, format, args);
	va_end(args);
	return written;
}

int vdprintf(int fd, const char *format, va_list args)
{
	struct fmt_sink sink = {
		.emit = sink_emit_fd,
		.fd = fd,
	};

	return format_vprintf(&sink, format, args);
}

int dprintf(int fd, const char *format, ...)
{
	va_list args;

	va_start(args, format);
	int written = vdprintf(fd, format, args);
	va_end(args);
	return written;
}

void perror(const char *prefix)
{
	int saved_errno = errno;
	const char *message = strerror(saved_errno);

	if (prefix && *prefix)
		fprintf(stderr, "%s: ", prefix);
	fprintf(stderr, "%s\n", message);
	errno = saved_errno;
}
