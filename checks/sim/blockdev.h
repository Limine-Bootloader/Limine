// The standard I/O that the host tool's device goes through, over a disk that
// refuses every seek, read, and write but those of whole blocks. Included
// ahead of limine.c. The device is what is opened for update. The environment
// gives:
// - BLOCKDEV_BLOCK: the size of the disk's blocks.
// - BLOCKDEV_BUFFER: the size of a stream's buffer until setvbuf(). Each read
//   from the disk fills the whole of it, as C99 leaves a C library to do.
// - BLOCKDEV_LOG: a file that what is refused goes to, but for a stream's
//   first read, by which the tool finds the size of the blocks.

#ifndef BLOCKDEV_H
#define BLOCKDEV_H

#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static FILE *blockdev;
static size_t blockdev_block;
static long blockdev_end;
static long blockdev_pos;
static bool blockdev_error;
static bool blockdev_used;
static bool blockdev_worked;

// Data read ahead, from blockdev_pos on, or, if dirty, written but not sent.
static char blockdev_buffer[1 << 16];
static size_t blockdev_buffer_size;
static size_t blockdev_held;
static size_t blockdev_taken;
static bool blockdev_dirty;

static inline bool blockdev_refuses(const char *what, long at, size_t bytes) {
    if ((size_t)at % blockdev_block == 0 && bytes % blockdev_block == 0) {
        blockdev_worked = true;
        return false;
    }
    if (blockdev_worked) {
        FILE *log = fopen(getenv("BLOCKDEV_LOG"), "a");
        fprintf(log, "%s at %ld of %lu bytes\n", what, at, (unsigned long)bytes);
        fclose(log);
    }
    errno = EINVAL;
    return true;
}

static inline FILE *blockdev_opened(FILE *f) {
    blockdev = f;
    if (f != NULL) {
        setvbuf(f, NULL, _IONBF, 0);
        fseek(f, 0, SEEK_END);
        blockdev_end = ftell(f);
        blockdev_block = (size_t)atol(getenv("BLOCKDEV_BLOCK"));
        blockdev_buffer_size = (size_t)atol(getenv("BLOCKDEV_BUFFER"));
        blockdev_pos = 0;
        blockdev_held = 0;
        blockdev_dirty = false;
        blockdev_error = false;
        blockdev_used = false;
        blockdev_worked = false;
    }
    return f;
}

static inline FILE *blockdev_fopen(const char *path, const char *mode) {
    FILE *f = fopen(path, mode);
    return strcmp(mode, "r+b") == 0 ? blockdev_opened(f) : f;
}

static inline int blockdev_fflush(FILE *f) {
    if (f != blockdev) {
        return fflush(f);
    }
    if (!blockdev_dirty) {
        return 0;
    }
    blockdev_dirty = false;
    if (blockdev_refuses("a write", blockdev_pos, blockdev_held)
     || fseek(f, blockdev_pos, SEEK_SET) != 0
     || fwrite(blockdev_buffer, 1, blockdev_held, f) != blockdev_held) {
        blockdev_held = 0;
        blockdev_error = true;
        return EOF;
    }
    blockdev_pos += (long)blockdev_held;
    blockdev_held = 0;
    return 0;
}

static inline int blockdev_fclose(FILE *f) {
    int ret = blockdev_fflush(f);
    if (f == blockdev) {
        blockdev = NULL;
    }
    return fclose(f) != 0 ? EOF : ret;
}

static inline int blockdev_setvbuf(FILE *f, char *buffer, int mode, size_t size) {
    if (f != blockdev) {
        return setvbuf(f, buffer, mode, size);
    }
    if (blockdev_used || mode != _IOFBF || size > sizeof(blockdev_buffer)) {
        return -1;
    }
    blockdev_buffer_size = size;
    return 0;
}

static inline int blockdev_fseek(FILE *f, long offset, int whence) {
    if (f != blockdev) {
        return fseek(f, offset, whence);
    }
    if (blockdev_fflush(f) != 0) {
        return -1;
    }
    blockdev_used = true;
    if (whence == SEEK_CUR) {
        offset += blockdev_pos - (long)(blockdev_held - blockdev_taken);
    }
    if (blockdev_refuses("a seek", offset, 0)) {
        return -1;
    }
    // As a disk does past its end, where a file would go along.
    if (offset > blockdev_end) {
        errno = EINVAL;
        return -1;
    }
    blockdev_held = 0;
    blockdev_pos = offset;
    return 0;
}

static inline size_t blockdev_fread(void *out, size_t size, size_t count, FILE *f) {
    if (f != blockdev) {
        return fread(out, size, count, f);
    }
    blockdev_used = true;
    size_t done = 0;
    while (done < size * count) {
        if (blockdev_held == 0 || blockdev_taken == blockdev_held) {
            if (blockdev_refuses("a read", blockdev_pos, blockdev_buffer_size)
             || fseek(f, blockdev_pos, SEEK_SET) != 0) {
                blockdev_error = true;
                break;
            }
            blockdev_held = fread(blockdev_buffer, 1, blockdev_buffer_size, f);
            blockdev_taken = 0;
            blockdev_pos += (long)blockdev_held;
            if (blockdev_held == 0) {
                break;
            }
        }
        size_t chunk = blockdev_held - blockdev_taken;
        if (chunk > size * count - done) {
            chunk = size * count - done;
        }
        memcpy((char *)out + done, blockdev_buffer + blockdev_taken, chunk);
        blockdev_taken += chunk;
        done += chunk;
    }
    return done / size;
}

static inline size_t blockdev_fwrite(const void *in, size_t size, size_t count, FILE *f) {
    if (f != blockdev) {
        return fwrite(in, size, count, f);
    }
    blockdev_used = true;
    for (size_t done = 0; done < size * count; ) {
        if (!blockdev_dirty) {
            blockdev_held = 0;
            blockdev_dirty = true;
        }
        size_t chunk = blockdev_buffer_size - blockdev_held;
        if (chunk > size * count - done) {
            chunk = size * count - done;
        }
        memcpy(blockdev_buffer + blockdev_held, (const char *)in + done, chunk);
        blockdev_held += chunk;
        done += chunk;
        if (blockdev_held == blockdev_buffer_size && blockdev_fflush(f) != 0) {
            return 0;
        }
    }
    return count;
}

static inline int blockdev_ferror(FILE *f) {
    return f == blockdev ? blockdev_error : ferror(f);
}

static inline void blockdev_clearerr(FILE *f) {
    if (f == blockdev) {
        blockdev_error = false;
    }
    clearerr(f);
}

static inline void blockdev_rewind(FILE *f) {
    blockdev_fseek(f, 0, SEEK_SET);
    blockdev_clearerr(f);
}

#define fopen blockdev_fopen
#define fclose blockdev_fclose
#define setvbuf blockdev_setvbuf
#define fseek blockdev_fseek
#define fread blockdev_fread
#define fwrite blockdev_fwrite
#define fflush blockdev_fflush
#undef ferror
#define ferror blockdev_ferror
#undef clearerr
#define clearerr blockdev_clearerr
#define rewind blockdev_rewind

#endif
