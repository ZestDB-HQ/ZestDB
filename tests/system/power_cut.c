// Loaded in the server with LD_PRELOAD, to simulate a power cut: $SYNC_LOG gets the size of each file when it was last synced,
// so that crash.py can cut the files there. $SYNC_DELAY, a file, holds the milliseconds that a sync takes.
#define _GNU_SOURCE
#include <dlfcn.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static void record(const char* what, const struct stat* file) {
    char line[64];
    int size = snprintf(line, sizeof line, "%s %llu %lld\n", what, (unsigned long long)file->st_ino, (long long)file->st_size);
    int log = open(getenv("SYNC_LOG"), O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (log < 0 || write(log, line, size) != size) {
        abort();
    }
    close(log);
}

static void wait_for_disk(void) {
    char text[16] = { 0 };
    int file = open(getenv("SYNC_DELAY"), O_RDONLY);
    if (file >= 0) {
        if (read(file, text, sizeof text - 1) > 0) {
            struct timespec delay = { 0, atoi(text) * 1000000L };
            nanosleep(&delay, NULL);
        }
        close(file);
    }
}

static int sync_file(const char* name, int fd) {
    int (*real)(int) = (int (*)(int))dlsym(RTLD_NEXT, name);
    struct stat before; // what is written during the sync may not be on the disk
    int known = fstat(fd, &before) == 0;
    wait_for_disk();
    int result = real(fd);
    if (known && result == 0) {
        record("SYNC", &before);
    }
    return result;
}

int fsync(int fd) { return sync_file("fsync", fd); }
int fdatasync(int fd) { return sync_file("fdatasync", fd); }

// The next file can get the number of a deleted one
static void gone(int folder, const char* path) {
    struct stat file;
    if (fstatat(folder, path, &file, AT_SYMLINK_NOFOLLOW) == 0 && S_ISREG(file.st_mode) && file.st_nlink == 1) {
        record("GONE", &file);
    }
}

int rename(const char* from, const char* to) {
    int (*real)(const char*, const char*) = (int (*)(const char*, const char*))dlsym(RTLD_NEXT, "rename");
    gone(AT_FDCWD, to);
    return real(from, to);
}

int unlink(const char* path) {
    int (*real)(const char*) = (int (*)(const char*))dlsym(RTLD_NEXT, "unlink");
    gone(AT_FDCWD, path);
    return real(path);
}

int remove(const char* path) {
    int (*real)(const char*) = (int (*)(const char*))dlsym(RTLD_NEXT, "remove");
    gone(AT_FDCWD, path);
    return real(path);
}

int unlinkat(int folder, const char* path, int flags) {
    int (*real)(int, const char*, int) = (int (*)(int, const char*, int))dlsym(RTLD_NEXT, "unlinkat");
    gone(folder, path);
    return real(folder, path, flags);
}
