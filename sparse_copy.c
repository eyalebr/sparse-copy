/*
 * sparse_copy.c - copy a file while turning runs of zeros into holes.
 *
 * Usage: ./sparse_copy <source_file> <destination_file> [buffer_size]
 *
 * A "sparse byte" is either the text character '0' (0x30) or a NUL byte
 * (0x00). Runs of sparse bytes are never written: the destination offset is
 * moved over them with lseek(), which leaves a hole in the file. The kernel
 * allocates no disk blocks for blocks that lie entirely inside a hole, and
 * returns 0x00 for every hole byte that is read back.
 *
 * All I/O is done directly with Linux system calls; <stdio.h> is not used.
 *
 * Exit codes: 0 - success, or the user declined to overwrite
 *             1 - any error
 */

/* -std=c17 hides the POSIX declarations (fchmod, ftruncate, ...), so they
 * must be requested explicitly, before the first #include. */
#define _POSIX_C_SOURCE 200809L
/* 64-bit off_t, so files over 2 GiB also work on 32-bit systems. */
#define _FILE_OFFSET_BITS 64

#include <errno.h>
#include <fcntl.h>      /* open() and the O_* flags */
#include <stdlib.h>     /* strtol(), malloc(), free() */
#include <string.h>     /* strlen(), strerror() */
#include <sys/stat.h>   /* stat(), fstat(), fchmod(), S_ISREG() */
#include <sys/types.h>
#include <unistd.h>     /* read(), write(), lseek(), ftruncate(), close() */

#define DEFAULT_BUFFER_SIZE 4096L
#define MIN_BUFFER_SIZE     64L
#define MAX_BUFFER_SIZE     1048576L    /* 1 MiB */
#define ANSWER_BUFFER_SIZE  256

/* Possible results of the overwrite question. */
enum answer { ANSWER_YES, ANSWER_NO, ANSWER_EOF, ANSWER_ERROR };

/* ------------------------------------------------------------------ */
/* Low-level helpers                                                   */
/* ------------------------------------------------------------------ */

/*
 * Write exactly len bytes. write() may legally write fewer bytes than asked
 * (a partial write), so we loop, advancing past what was already written.
 * EINTR means a signal arrived before anything was written: just retry.
 * Returns 0 on success, -1 on failure (errno is set).
 */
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
        if (n == 0) {           /* no progress: avoid an endless loop */
            errno = EIO;
            return -1;
        }
        done += (size_t)n;
    }
    return 0;
}

/* read() that is restarted if a signal interrupts it (EINTR). */
static ssize_t read_retry(int fd, char *buf, size_t len)
{
    ssize_t n;

    do {
        n = read(fd, buf, len);
    } while (n == -1 && errno == EINTR);
    return n;
}

/* Write a C string. Returns 0 on success, -1 on failure. */
static int print_str(int fd, const char *s)
{
    return write_all(fd, s, strlen(s));
}

/*
 * Print "sparse_copy: <what> '<name>': <reason>" to standard error.
 * name and reason may be NULL. The write results are deliberately ignored:
 * if stderr itself is broken there is nowhere left to report to, and the
 * caller exits with code 1 anyway.
 */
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

/* Report a failed system call. errno is saved first, because the write()
 * calls that print the message could overwrite it. */
static void print_sys_error(const char *what, const char *name)
{
    int saved_errno = errno;

    print_error(what, name, strerror(saved_errno));
}

/* ------------------------------------------------------------------ */
/* Argument parsing                                                    */
/* ------------------------------------------------------------------ */

/*
 * Convert the optional third argument with strtol(). Rejected: an empty
 * string, trailing non-digits ("12abc"), overflow (ERANGE), and values
 * outside [64, 1048576]. Returns 0 on success, -1 if invalid.
 */
static int parse_buffer_size(const char *text, size_t *size)
{
    char *end;
    long value;

    errno = 0;      /* strtol() reports overflow only through errno */
    value = strtol(text, &end, 10);
    if (end == text || *end != '\0' || errno == ERANGE)
        return -1;
    if (value < MIN_BUFFER_SIZE || value > MAX_BUFFER_SIZE)
        return -1;

    *size = (size_t)value;
    return 0;
}

/* ------------------------------------------------------------------ */
/* Overwrite confirmation                                              */
/* ------------------------------------------------------------------ */

/*
 * Ask whether to overwrite, repeating until a line holding exactly one of
 * y/Y/n/N arrives, or until end of input.
 *
 * One read() can return part of a line or several lines (when input comes
 * from a pipe), so characters are consumed one by one from a local buffer
 * and a line is judged only when its '\n' is reached.
 */
static enum answer ask_overwrite(const char *dst_path)
{
    char buf[ANSWER_BUFFER_SIZE];
    ssize_t count = 0;          /* bytes held in buf */
    ssize_t pos = 0;            /* next unread byte in buf */

    for (;;) {
        char first = '\0';      /* first character of the line */
        size_t line_len = 0;    /* line length, without '\n' */
        int at_eof = 0;

        if (print_str(STDOUT_FILENO, "Destination file '") == -1 ||
            print_str(STDOUT_FILENO, dst_path) == -1 ||
            print_str(STDOUT_FILENO,
                      "' already exists. Copying will overwrite its contents.\n"
                      "Do you want to continue? (y/n): ") == -1)
            return ANSWER_ERROR;

        for (;;) {
            char c;

            if (pos == count) {             /* buffer used up: refill */
                count = read_retry(STDIN_FILENO, buf, sizeof buf);
                pos = 0;
                if (count == -1)
                    return ANSWER_ERROR;
                if (count == 0) {           /* 0 means end of input */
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
        /* Anything else, including an empty line: ask again. */
    }
}

/* ------------------------------------------------------------------ */
/* Sparse copy                                                         */
/* ------------------------------------------------------------------ */

/* Is this byte one that may become part of a hole? */
static int is_sparse_byte(char c)
{
    return c == '0' || c == '\0';
}

/*
 * Copy src_fd to dst_fd, skipping zero runs, then fix the final size.
 * Returns 0 on success, -1 on failure (the error is already printed).
 */
static int copy_sparse(int src_fd, int dst_fd, char *buf, size_t buffer_size,
                       const char *src_path, const char *dst_path)
{
    off_t total_bytes_read = 0;

    for (;;) {
        size_t len, pos = 0;

        /* Step 1: fill the buffer. A short read is fine; we simply use the
         * number of bytes that arrived. 0 means end of file. */
        ssize_t n = read_retry(src_fd, buf, buffer_size);
        if (n == -1) {
            print_sys_error("cannot read source file", src_path);
            return -1;
        }
        if (n == 0)
            break;
        len = (size_t)n;
        total_bytes_read += n;

        /* Step 2: split the buffer into maximal runs of one kind, and issue
         * one system call per run (never one per byte). */
        while (pos < len) {
            size_t start = pos;
            int sparse = is_sparse_byte(buf[start]);

            while (pos < len && is_sparse_byte(buf[pos]) == sparse)
                pos++;

            if (sparse) {
                /* Zero run: SEEK_CUR moves the offset forward relative to
                 * the current position. Nothing is written, so the skipped
                 * range becomes a hole. */
                if (lseek(dst_fd, (off_t)(pos - start), SEEK_CUR) ==
                    (off_t)-1) {
                    print_sys_error("cannot seek in destination file",
                                    dst_path);
                    return -1;
                }
            } else if (write_all(dst_fd, buf + start, pos - start) == -1) {
                /* Data run: must be written in full. */
                print_sys_error("cannot write destination file", dst_path);
                return -1;
            }
        }
    }

    /* Step 3: lseek() alone never changes st_size. If the source ended with
     * a zero run, the destination is still too short, so ftruncate() sets
     * the exact logical length and extends the file with a trailing hole. */
    if (ftruncate(dst_fd, total_bytes_read) == -1) {
        print_sys_error("cannot set size of destination file", dst_path);
        return -1;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* Opening the files                                                   */
/* ------------------------------------------------------------------ */

/*
 * Open the source and verify that it is a regular file.
 * O_RDONLY   - read access only.
 * O_NONBLOCK - no effect on regular files, but without it open() on a FIFO
 *              would wait forever for a writer, before we could reject it.
 * fstat() examines the descriptor we opened, so the file cannot be swapped
 * between the check and its use. Returns the descriptor, or -1.
 */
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

/*
 * Open the destination, asking first if it already exists.
 * On success returns 0 and stores the descriptor in *dst_fd.
 * Returns 1 if the user declined, -1 on error (already printed).
 */
static int open_destination(const char *path, const struct stat *src_stat,
                            int *dst_fd)
{
    struct stat dst_stat;
    int flags;

    if (stat(path, &dst_stat) == 0) {
        /* The same device and inode mean the same file, even under another
         * name or through a link. O_TRUNC would erase the source before it
         * was read, so this has to be refused before open(). */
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
        case ANSWER_EOF:        /* no approval was given: do not overwrite */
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
        /* O_WRONLY - write access only.
         * O_CREAT  - create the file if it is missing.
         * O_TRUNC  - discard the old contents; otherwise old data would
         *            show through wherever we skip instead of writing. */
        flags = O_WRONLY | O_CREAT | O_TRUNC;
    } else if (errno == ENOENT) {
        /* O_EXCL makes open() fail if the file appeared after stat(), so a
         * file is never overwritten without asking. */
        flags = O_WRONLY | O_CREAT | O_EXCL;
    } else {
        print_sys_error("cannot stat destination file", path);
        return -1;
    }

    /* A new file is private (0600) during the copy; fchmod() sets the final
     * permissions. The mode does not affect a file that already exists. */
    *dst_fd = open(path, flags, S_IRUSR | S_IWUSR);
    if (*dst_fd == -1) {
        print_sys_error("cannot open destination file", path);
        return -1;
    }
    return 0;
}

/* ------------------------------------------------------------------ */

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

    /* Allocated before the destination is opened, so that running out of
     * memory cannot leave a truncated destination behind. */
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

    /* Give the destination the source's rwx bits. Unlike the mode argument
     * of open(), fchmod() is not reduced by the umask. */
    if (fchmod(dst_fd, src_stat.st_mode & 0777) == -1) {
        print_sys_error("cannot set permissions of destination file",
                        dst_path);
        goto cleanup;
    }
    status = EXIT_SUCCESS;

cleanup:
    free(buf);
    /* close() is checked too: a delayed write error can surface only here.
     * It is not retried on EINTR, because Linux has already released the
     * descriptor by then. */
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
