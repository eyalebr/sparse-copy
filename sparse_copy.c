/*
 * sparse_copy.c - copy a file, turning runs of '0' (0x30) and NUL (0x00)
 * bytes into holes. Uses Linux system calls only, without <stdio.h>.
 *
 * Usage: ./sparse_copy <source_file> <destination_file> [buffer_size]
 * Exit codes: 0 - success or declined by user, 1 - error
 */

/* Needed with -std=c17 to declare fchmod(), ftruncate(), etc. */
#define _POSIX_C_SOURCE 200809L
/* Support files over 2 GiB. */
#define _FILE_OFFSET_BITS 64

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#define DEFAULT_BUFFER_SIZE 4096L
#define MIN_BUFFER_SIZE     64L
#define MAX_BUFFER_SIZE     1048576L    /* 1 MiB */
#define ANSWER_BUFFER_SIZE  256

enum answer { ANSWER_YES, ANSWER_NO, ANSWER_EOF, ANSWER_ERROR };

/* Write all len bytes: continue after a partial write, retry on EINTR.
 * Returns 0, or -1 on failure. */
static int write_all(int fd, const char *buf, size_t len)
{
    size_t done = 0;

    while (done < len) {
        ssize_t n = write(fd, buf + done, len - done);
        if (n == -1) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        if (n == 0) {           /* no progress */
            errno = EIO;
            return -1;
        }
        done += (size_t)n;
    }
    return 0;
}

/* read() that is retried on EINTR. */
static ssize_t read_retry(int fd, char *buf, size_t len)
{
    ssize_t n;

    do {
        n = read(fd, buf, len);
    } while (n == -1 && errno == EINTR);
    return n;
}

static int print_str(int fd, const char *s)
{
    return write_all(fd, s, strlen(s));
}

/* Print an error message to stderr. name and reason may be NULL. */
static void print_error(const char *what, const char *name, const char *reason)
{
    (void)print_str(STDERR_FILENO, "sparse_copy: ");
    (void)print_str(STDERR_FILENO, what);
    if (name != NULL) {
        (void)print_str(STDERR_FILENO, " '");
        (void)print_str(STDERR_FILENO, name);
        (void)print_str(STDERR_FILENO, "'");
    }
    if (reason != NULL) {
        (void)print_str(STDERR_FILENO, ": ");
        (void)print_str(STDERR_FILENO, reason);
    }
    (void)print_str(STDERR_FILENO, "\n");
}

/* Report a failed system call. errno is saved because write() may change it. */
static void print_sys_error(const char *what, const char *name)
{
    int saved_errno = errno;

    print_error(what, name, strerror(saved_errno));
}

/* Parse buffer_size and check its range. Returns 0, or -1 if invalid. */
static int parse_buffer_size(const char *text, size_t *size)
{
    char *end;
    long value;

    errno = 0;
    value = strtol(text, &end, 10);
    if (end == text || *end != '\0' || errno == ERANGE)
        return -1;
    if (value < MIN_BUFFER_SIZE || value > MAX_BUFFER_SIZE)
        return -1;

    *size = (size_t)value;
    return 0;
}

/* Ask until the user enters y/Y/n/N or input ends. One read() may return
 * several lines, so the input is split at each '\n'. */
static enum answer ask_overwrite(const char *dst_path)
{
    char buf[ANSWER_BUFFER_SIZE];
    ssize_t count = 0;
    ssize_t pos = 0;

    for (;;) {
        char first = '\0';
        size_t line_len = 0;
        int at_eof = 0;

        if (print_str(STDOUT_FILENO, "Destination file '") == -1 ||
            print_str(STDOUT_FILENO, dst_path) == -1 ||
            print_str(STDOUT_FILENO,
                      "' already exists. Copying will overwrite its contents.\n"
                      "Do you want to continue? (y/n): ") == -1)
            return ANSWER_ERROR;

        for (;;) {
            char c;

            if (pos == count) {             /* buffer empty: refill */
                count = read_retry(STDIN_FILENO, buf, sizeof buf);
                pos = 0;
                if (count == -1)
                    return ANSWER_ERROR;
                if (count == 0) {           /* EOF */
                    at_eof = 1;
                    break;
                }
            }
            c = buf[pos++];
            if (c == '\n')
                break;
            if (line_len == 0)
                first = c;
            line_len++;
        }

        if (line_len == 1) {
            if (first == 'y' || first == 'Y')
                return ANSWER_YES;
            if (first == 'n' || first == 'N')
                return ANSWER_NO;
        }
        if (at_eof)
            return ANSWER_EOF;
        /* Any other input: ask again. */
    }
}

static int is_sparse_byte(char c)
{
    return c == '0' || c == '\0';
}

/* Copy src_fd to dst_fd, leaving holes in place of zero runs.
 * Returns 0, or -1 on failure. */
static int copy_sparse(int src_fd, int dst_fd, char *buf, size_t buffer_size,
                       const char *src_path, const char *dst_path)
{
    off_t total_bytes_read = 0;

    for (;;) {
        size_t len, pos = 0;

        /* Step 1: fill the buffer. read() returns 0 at end of file. */
        ssize_t n = read_retry(src_fd, buf, buffer_size);
        if (n == -1) {
            print_sys_error("cannot read source file", src_path);
            return -1;
        }
        if (n == 0)
            break;
        len = (size_t)n;
        total_bytes_read += n;

        /* Step 2: split the buffer into runs of zeros and runs of data, with
         * one system call per run. */
        while (pos < len) {
            size_t start = pos;
            int sparse = is_sparse_byte(buf[start]);

            while (pos < len && is_sparse_byte(buf[pos]) == sparse)
                pos++;

            if (sparse) {
                /* SEEK_CUR: move forward from the current offset without
                 * writing. The skipped range becomes a hole. */
                if (lseek(dst_fd, (off_t)(pos - start), SEEK_CUR) ==
                    (off_t)-1) {
                    print_sys_error("cannot seek in destination file",
                                    dst_path);
                    return -1;
                }
            } else if (write_all(dst_fd, buf + start, pos - start) == -1) {
                print_sys_error("cannot write destination file", dst_path);
                return -1;
            }
        }
    }

    /* Step 3: lseek() does not change the file size, so ftruncate() sets it
     * in case the source ended with zeros. */
    if (ftruncate(dst_fd, total_bytes_read) == -1) {
        print_sys_error("cannot set size of destination file", dst_path);
        return -1;
    }
    return 0;
}

/* Open the source and check that it is a regular file.
 * O_RDONLY: read only. O_NONBLOCK: do not hang if it is a FIFO.
 * Returns the descriptor, or -1. */
static int open_source(const char *path, struct stat *st)
{
    int fd = open(path, O_RDONLY | O_NONBLOCK);

    if (fd == -1) {
        print_sys_error("cannot open source file", path);
        return -1;
    }
    if (fstat(fd, st) == -1) {
        print_sys_error("cannot stat source file", path);
    } else if (!S_ISREG(st->st_mode)) {
        print_error("source is not a regular file", path, NULL);
    } else {
        return fd;
    }

    if (close(fd) == -1)
        print_sys_error("cannot close source file", path);
    return -1;
}

/* Open the destination, asking first if it exists.
 * Returns 0 on success, 1 if the user declined, -1 on error. */
static int open_destination(const char *path, const struct stat *src_stat,
                            int *dst_fd)
{
    struct stat dst_stat;
    int flags;

    if (stat(path, &dst_stat) == 0) {
        /* Same device and inode: same file. O_TRUNC would erase the source. */
        if (dst_stat.st_dev == src_stat->st_dev &&
            dst_stat.st_ino == src_stat->st_ino) {
            print_error("source and destination are the same file", path,
                        NULL);
            return -1;
        }
        if (!S_ISREG(dst_stat.st_mode)) {
            print_error("destination is not a regular file", path, NULL);
            return -1;
        }

        switch (ask_overwrite(path)) {
        case ANSWER_YES:
            break;
        case ANSWER_NO:
        case ANSWER_EOF:        /* EOF is treated as "no" */
            if (print_str(STDOUT_FILENO,
                          "Copy operation aborted by user.\n") == -1) {
                print_sys_error("cannot write to standard output", NULL);
                return -1;
            }
            return 1;
        default:
            print_sys_error("cannot get confirmation from user", NULL);
            return -1;
        }
        /* O_WRONLY: write only. O_CREAT: create if missing.
         * O_TRUNC: discard the old contents. */
        flags = O_WRONLY | O_CREAT | O_TRUNC;
    } else if (errno == ENOENT) {
        /* O_EXCL: fail if the file was created after the stat() check. */
        flags = O_WRONLY | O_CREAT | O_EXCL;
    } else {
        print_sys_error("cannot stat destination file", path);
        return -1;
    }

    /* Mode 0600 for a new file; fchmod() sets the final permissions. */
    *dst_fd = open(path, flags, S_IRUSR | S_IWUSR);
    if (*dst_fd == -1) {
        print_sys_error("cannot open destination file", path);
        return -1;
    }
    return 0;
}

int main(int argc, char *argv[])
{
    const char *src_path, *dst_path;
    size_t buffer_size = (size_t)DEFAULT_BUFFER_SIZE;
    struct stat src_stat;
    int src_fd = -1, dst_fd = -1;
    char *buf = NULL;
    int status = EXIT_FAILURE;
    int result;

    if (argc != 3 && argc != 4) {
        (void)print_str(STDERR_FILENO,
                        "Usage: ./sparse_copy <source_file> "
                        "<destination_file> [buffer_size]\n");
        return EXIT_FAILURE;
    }
    src_path = argv[1];
    dst_path = argv[2];

    if (argc == 4 && parse_buffer_size(argv[3], &buffer_size) == -1) {
        print_error("invalid buffer size", argv[3],
                    "must be an integer between 64 and 1048576");
        return EXIT_FAILURE;
    }

    src_fd = open_source(src_path, &src_stat);
    if (src_fd == -1)
        return EXIT_FAILURE;

    buf = malloc(buffer_size);
    if (buf == NULL) {
        print_sys_error("cannot allocate buffer", NULL);
        goto cleanup;
    }

    result = open_destination(dst_path, &src_stat, &dst_fd);
    if (result != 0) {
        if (result == 1)
            status = EXIT_SUCCESS;
        goto cleanup;
    }

    if (copy_sparse(src_fd, dst_fd, buf, buffer_size, src_path,
                    dst_path) == -1)
        goto cleanup;

    /* Copy the source permissions; fchmod() is not affected by the umask. */
    if (fchmod(dst_fd, src_stat.st_mode & 0777) == -1) {
        print_sys_error("cannot set permissions of destination file",
                        dst_path);
        goto cleanup;
    }
    status = EXIT_SUCCESS;

cleanup:
    free(buf);
    /* close() may report a delayed write error, so it is checked too. */
    if (dst_fd != -1 && close(dst_fd) == -1) {
        print_sys_error("cannot close destination file", dst_path);
        status = EXIT_FAILURE;
    }
    if (src_fd != -1 && close(src_fd) == -1) {
        print_sys_error("cannot close source file", src_path);
        status = EXIT_FAILURE;
    }
    return status;
}
