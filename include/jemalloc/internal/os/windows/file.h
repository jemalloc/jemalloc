#ifndef JEMALLOC_INTERNAL_OS_WINDOWS_FILE_H
#define JEMALLOC_INTERNAL_OS_WINDOWS_FILE_H

/*
 * Windows file-I/O backend, via the C runtime io.h (_read/_write).
 */
#include "jemalloc/internal/jemalloc_preamble.h"

#include <io.h>
#include <sys/stat.h>

JEMALLOC_ALWAYS_INLINE ssize_t
os_file_write_once(int fd, const void *buf, size_t bytes) {
	return (ssize_t)write(fd, buf, (unsigned int)bytes);
}

JEMALLOC_ALWAYS_INLINE ssize_t
os_file_read_once(int fd, void *buf, size_t bytes) {
	return (ssize_t)read(fd, buf, (unsigned int)bytes);
}

/* No EINTR/signal-interruption semantics on Windows: never retry on error. */
JEMALLOC_ALWAYS_INLINE ssize_t
os_file_write(int fd, const void *buf, size_t bytes) {
	size_t bytes_written = 0;
	do {
		ssize_t result = os_file_write_once(fd,
		    &((const byte_t *)buf)[bytes_written], bytes - bytes_written);
		if (result < 0) {
			return result;
		}
		bytes_written += result;
	} while (bytes_written < bytes);
	return bytes_written;
}

JEMALLOC_ALWAYS_INLINE ssize_t
os_file_read(int fd, void *buf, size_t bytes) {
	size_t bytes_read = 0;
	do {
		ssize_t result = os_file_read_once(
		    fd, &((byte_t *)buf)[bytes_read], bytes - bytes_read);
		if (result < 0) {
			return result;
		} else if (result == 0) {
			break;
		}
		bytes_read += result;
	} while (bytes_read < bytes);
	return bytes_read;
}

JEMALLOC_ALWAYS_INLINE ssize_t
os_readlink(const char *path, char *buf, size_t bufsize) {
	/* No symlink concept used here on Windows. */
	(void)path;
	(void)buf;
	(void)bufsize;
	return -1;
}

JEMALLOC_ALWAYS_INLINE int
os_file_open(const char *path, int flags, int mode) {
	/* The CRT only knows read-only versus read-write. */
	int pmode = (mode & 0200) ? (_S_IREAD | _S_IWRITE) : _S_IREAD;
	return _open(path, flags, pmode);
}

JEMALLOC_ALWAYS_INLINE int
os_file_create(const char *path, int mode) {
	return os_file_open(path,
	    _O_WRONLY | _O_CREAT | _O_TRUNC | _O_BINARY | _O_NOINHERIT, mode);
}

JEMALLOC_ALWAYS_INLINE int
os_file_close(int fd) {
	return _close(fd);
}

#endif /* JEMALLOC_INTERNAL_OS_WINDOWS_FILE_H */
