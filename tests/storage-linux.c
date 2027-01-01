#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <signal.h>
#include <sys/wait.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/uio.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/xattr.h>
#include <unistd.h>

#define CHECK(expr) do { if (!(expr)) { \
    printf("FAIL line %d: %s errno=%d\n", __LINE__, #expr, errno); exit(1); \
} } while (0)

enum { Bytes = 3 * 128 * 1024 + 71, Threads = 4 };
static int writing;

static void *transfer(void *arg)
{
    unsigned id = (uintptr_t)arg;
    char path[64];
    snprintf(path, sizeof(path), "/data/ipc/file%u", id);
    unsigned char *data = malloc(Bytes);
    CHECK(data);
    int fd = open(path, writing ? O_RDWR | O_CREAT | O_EXCL : O_RDONLY, 0640);
    CHECK(fd >= 0);
    if (writing) {
        for (unsigned i = 0; i < Bytes; ++i)
            data[i] = (i + id * 7) % 251;
        CHECK(write(fd, data, Bytes) == Bytes);
        CHECK(fsync(fd) == 0);
    }
    memset(data, 0, Bytes);
    CHECK(pread(fd, data, Bytes, 0) == Bytes);
    CHECK(lseek(fd, 0, SEEK_END) == Bytes);
    CHECK(read(fd, data, 1) == 0);
    for (unsigned i = 0; i < Bytes; ++i)
        CHECK(data[i] == (i + id * 7) % 251);
    CHECK(close(fd) == 0);
    free(data);
    return NULL;
}

#ifndef MAP_FIXED_NOREPLACE
#define MAP_FIXED_NOREPLACE 0x100000
#endif

struct map_race {
    pthread_barrier_t barrier;
    int fd;
    void *address;
    unsigned winners;
};

static void *map_without_replacement(void *arg)
{
    struct map_race *race = arg;
    pthread_barrier_wait(&race->barrier);
    void *result = mmap(race->address, 4096, PROT_READ, MAP_SHARED | MAP_FIXED_NOREPLACE, race->fd, 0);
    if (result == MAP_FAILED)
        CHECK(errno == EEXIST);
    else {
        CHECK(result == race->address);
        __atomic_add_fetch(&race->winners, 1, __ATOMIC_RELAXED);
    }
    return NULL;
}

static void concurrent_map(int fd)
{
    struct map_race race = {.fd = fd};
    CHECK(pthread_barrier_init(&race.barrier, NULL, Threads + 1) == 0);
    pthread_t threads[Threads];
    for (unsigned i = 0; i < Threads; ++i)
        CHECK(pthread_create(&threads[i], NULL, map_without_replacement, &race) == 0);
    race.address = mmap(NULL, 4096, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(race.address != MAP_FAILED && !munmap(race.address, 4096));
    pthread_barrier_wait(&race.barrier);
    for (unsigned i = 0; i < Threads; ++i)
        CHECK(pthread_join(threads[i], NULL) == 0);
    CHECK(race.winners == 1 && !memcmp(race.address, "hello!", 6));
    CHECK(!munmap(race.address, 4096));
    CHECK(!pthread_barrier_destroy(&race.barrier));
}

static void killed_lock_owner(const char *path, int observer)
{
    int ready[2];
    CHECK(!pipe(ready));
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        CHECK(!close(ready[0]));
        int owner = open(path, O_RDWR);
        CHECK(owner >= 0 && !flock(owner, LOCK_EX | LOCK_NB));
        CHECK(write(ready[1], "R", 1) == 1);
        for (;;) pause();
    }
    char byte;
    CHECK(!close(ready[1]) && read(ready[0], &byte, 1) == 1);
    CHECK(flock(observer, LOCK_EX | LOCK_NB) == -1 && errno == EAGAIN);
    CHECK(!kill(child, SIGKILL));
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
    CHECK(!flock(observer, LOCK_EX | LOCK_NB));
    CHECK(!flock(observer, LOCK_UN));
    CHECK(!close(ready[0]));
}

static void mapped_file(void)
{
    const char *path = "/data/ipc/mapped";
    int fd = open(path, writing ? O_RDWR | O_CREAT | O_EXCL : O_RDONLY, 0600);
    CHECK(fd >= 0);
    char test[16] = {0};
    if (writing) {
        killed_lock_owner(path, fd);
        const size_t boundary = 64UL << 20;
        const size_t length = boundary + 4096;
        CHECK(!ftruncate(fd, length));
        char *large = mmap(NULL, length, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
        CHECK(large != MAP_FAILED);
        large[boundary - 1] = 1;
        large[boundary] = 2;
        CHECK(large[boundary - 1] == 1 && large[boundary] == 2);
        CHECK(!munmap(large, length));
        CHECK(ftruncate(fd, 4 * 4096) == 0);
        CHECK(fsetxattr(fd, "user.test", "first", 5, XATTR_CREATE) == 0);
        CHECK(setxattr(path, "user.test", "other", 5, XATTR_CREATE) < 0 && errno == EEXIST);
        CHECK(setxattr(path, "user.test", "saved", 5, XATTR_REPLACE) == 0);
        CHECK(setxattr(path, "user.temp", "tmp", 3, 0) == 0);
        CHECK(fremovexattr(fd, "user.temp") == 0);
        int other = open(path, O_RDWR);
        CHECK(other >= 0);
        CHECK(flock(fd, LOCK_EX) == 0);
        CHECK(flock(other, LOCK_SH | LOCK_NB) == -1 && errno == EAGAIN);
        CHECK(flock(fd, LOCK_UN) == 0);
        CHECK(flock(other, LOCK_SH | LOCK_NB) == 0);
        struct flock range = {.l_type = F_WRLCK, .l_start = 123, .l_len = 6};
        CHECK(fcntl(fd, F_SETLK, &range) == 0);
        CHECK(fcntl(other, F_GETLK, &range) == 0 && range.l_type == F_UNLCK);
        char *a = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        char *b = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, other, 0);
        CHECK(a != MAP_FAILED && b != MAP_FAILED);
        memcpy(a, "hello", 5);
        CHECK(!memcmp(b, "hello", 5));
        CHECK(pwrite(other, "!", 1, 5) == 1 && a[5] == '!');
        concurrent_map(fd);
        char *p = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
        CHECK(p != MAP_FAILED && !memcmp(p, "hello!", 6));
        p[0] = 'x';
        CHECK(munmap(p, 4096) == 0);
        // mov eax, SYS_getpid; syscall; ret. Patch only the executable snapshot.
        static const unsigned char code[] = {0xb8, 39, 0, 0, 0, 0x0f, 0x05, 0xc3};
        unsigned char prefix[256];
        memset(prefix, 0x90, sizeof(prefix));
        CHECK(pwrite(fd, prefix, sizeof(prefix), 4096) == sizeof(prefix));
        CHECK(pwrite(fd, code, sizeof(code), 4096 + sizeof(prefix)) == sizeof(code));
        void *rx = mmap(NULL, 4096, PROT_READ | PROT_EXEC, MAP_PRIVATE, fd, 4096);
        CHECK(rx != MAP_FAILED);
        CHECK(((pid_t (*)(void))rx)() == getpid());
        CHECK(pread(other, test, sizeof(code), 4096 + sizeof(prefix)) == sizeof(code));
        CHECK(!memcmp(test, code, sizeof(code)));
        CHECK(munmap(rx, 4096) == 0);
        char *middle = mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 4096);
        char *whole = mmap(NULL, 16384, PROT_READ | PROT_WRITE, MAP_SHARED, other, 0);
        char *tail = mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_SHARED, other, 8192);
        CHECK(middle != MAP_FAILED && whole != MAP_FAILED && tail != MAP_FAILED);
        CHECK(!memcmp(whole, "hello!", 6));
        middle[4097] = 'm';
        CHECK(whole[8193] == 'm' && tail[1] == 'm');
        CHECK(munmap(whole + 4096, 8192) == 0);
        whole[12288] = 't';
        CHECK(tail[4096] == 't');
        CHECK(munmap(middle, 8192) == 0 && munmap(tail, 8192) == 0);
        CHECK(munmap(whole, 4096) == 0 && munmap(whole + 12288, 4096) == 0);
        CHECK(close(other) == 0);
        b[0] = 'H';
        CHECK(msync(b, 4096, MS_SYNC) == 0);
        CHECK(munmap(a, 4096) == 0 && munmap(b, 4096) == 0);
        CHECK(fsync(fd) == 0);
    }
    CHECK(pread(fd, test, 6, 0) == 6 && !memcmp(test, "Hello!", 6));
    CHECK(pread(fd, test, 1, 8193) == 1 && test[0] == 'm');
    CHECK(pread(fd, test, 1, 12288) == 1 && test[0] == 't');
    CHECK(getxattr(path, "user.test", NULL, 0) == 5);
    CHECK(fgetxattr(fd, "user.test", test, 1) < 0 && errno == ERANGE);
    CHECK(fgetxattr(fd, "user.test", test, sizeof(test)) == 5 && !memcmp(test, "saved", 5));
    CHECK(listxattr(path, test, sizeof(test)) == 10 && !strcmp(test, "user.test"));
    CHECK(getxattr(path, "user.temp", NULL, 0) < 0 && errno == ENODATA);
    CHECK(close(fd) == 0);
}

static void operations(void)
{
    int dir = open("/data/ipc", O_RDONLY | O_DIRECTORY);
    CHECK(dir >= 0);
    int fd = openat(dir, "first", O_CREAT | O_EXCL | O_RDWR, 0600);
    CHECK(fd >= 0);
    CHECK(openat(dir, "first", O_CREAT | O_EXCL | O_RDWR, 0600) < 0 && errno == EEXIST);
    struct iovec vector[] = {{"abc", 3}, {"def", 3}};
    CHECK(writev(fd, vector, 2) == 6);
    CHECK(pwrite(fd, "X", 1, 2) == 1);
    CHECK(lseek(fd, 0, SEEK_CUR) == 6);
    int alias = dup(fd);
    CHECK(alias >= 0);
    CHECK(lseek(alias, 0, SEEK_SET) == 0);
    char data[16] = {0};
    CHECK(read(fd, data, 2) == 2);
    CHECK(read(alias, data + 2, 4) == 4);
    CHECK(!memcmp(data, "abXdef", 6));
    CHECK(close(fd) == 0);
    CHECK(renameat(dir, "first", dir, "second") == 0);
    CHECK(rename("/data/ipc/second", "/tmp/outside") < 0 && errno == EXDEV);
    struct stat st, other;
    CHECK(fstatat(dir, "second", &st, 0) == 0 && st.st_size == 6);
    CHECK(fstat(alias, &other) == 0 && st.st_ino == other.st_ino);
    CHECK(st.st_uid == geteuid() && st.st_gid == getegid());
    CHECK(ftruncate(alias, 3) == 0);
    CHECK(fchmod(alias, 0644) == 0);
    CHECK(fstat(alias, &st) == 0 && st.st_size == 3 && (st.st_mode & 0777) == 0644);
    CHECK(fdatasync(alias) == 0);
    fd = openat(dir, "second", O_WRONLY | O_APPEND);
    CHECK(fd >= 0 && write(fd, "Q", 1) == 1);
    CHECK(close(fd) == 0);
    CHECK(unlinkat(dir, "second", 0) == 0);
    CHECK(fstatat(dir, "second", &st, 0) == -1 && errno == ENOENT);
    CHECK(pread(alias, data, sizeof(data), 0) == 4 && !memcmp(data, "abXQ", 4));
    CHECK(fstat(alias, &st) == 0 && st.st_nlink == 0);
    CHECK(close(alias) == 0);
    CHECK(mkdirat(dir, "child", 0755) == 0);
    int child = openat(dir, "child", O_RDONLY | O_DIRECTORY);
    CHECK(child >= 0);
    CHECK(renameat(dir, "child", dir, "moved") == 0);
    CHECK(openat(child, "/data/ipc/child/nested", O_CREAT | O_RDWR, 0600) == -1 && errno == ENOENT);
    fd = openat(child, "nested", O_RDWR | O_CREAT | O_DSYNC, 0600);
    CHECK(fd >= 0 && write(fd, "OK", 2) == 2);
    CHECK(close(fd) == 0 && close(child) == 0);
    CHECK(unlinkat(dir, "moved/nested", 0) == 0);
    CHECK(unlinkat(dir, "moved", AT_REMOVEDIR) == 0);
    CHECK(fsync(dir) == 0);
    CHECK(close(dir) == 0);
}

static void links(void)
{
    int dir = open("/data/ipc", O_DIRECTORY | O_RDONLY);
    CHECK(dir >= 0);
    if (writing) {
        CHECK(symlinkat("../linux.dat", dir, "relative") == 0);
        CHECK(symlink("/data/ipc", "/data/absolute") == 0);
        CHECK(symlink("missing", "/data/ipc/dangling") == 0);
        CHECK(symlink("loop", "/data/ipc/loop") == 0);
        CHECK(symlink("/outside", "/data/ipc/escape") == 0);
        CHECK(symlink("again", "/data/ipc/relative") < 0 && errno == EEXIST);
        CHECK(symlink("dangling", "/data/absolute/remove") == 0);
        CHECK(unlink("/data/absolute/remove") == 0);
        CHECK(fsync(dir) == 0);
    }
    char buf[32] = {0};
    CHECK(readlinkat(dir, "relative", buf, 4) == 4 && !memcmp(buf, "../l", 4));
    CHECK(readlink("/data/absolute/relative", buf, sizeof(buf)) == 12);
    CHECK(!strcmp(buf, "../linux.dat"));
    struct stat st;
    CHECK(lstat("/data/absolute/relative", &st) == 0 && S_ISLNK(st.st_mode));
    CHECK(stat("/data/absolute/relative", &st) == 0 && S_ISREG(st.st_mode));
    CHECK(lstat("/data/ipc/dangling", &st) == 0 && S_ISLNK(st.st_mode));
    CHECK(stat("/data/ipc/dangling", &st) < 0 && errno == ENOENT);
    CHECK(stat("/data/ipc/loop", &st) < 0 && errno == ELOOP);
    CHECK(stat("/data/ipc/escape", &st) < 0 && errno == EACCES);
    CHECK(openat(dir, "relative", O_RDONLY | O_NOFOLLOW) < 0 && errno == ELOOP);
    int fd = openat(dir, "relative", O_PATH | O_NOFOLLOW);
    CHECK(fd >= 0 && fstat(fd, &st) == 0 && S_ISLNK(st.st_mode));
    CHECK(close(fd) == 0);
    fd = openat(dir, "relative", O_RDONLY);
    CHECK(fd >= 0 && read(fd, buf, 11) == 11 && !memcmp(buf, "linux-write", 11));
    CHECK(close(fd) == 0 && close(dir) == 0);
    fd = open("/data/linux-link", O_RDONLY);
    CHECK(fd >= 0 && read(fd, buf, 11) == 11 && !memcmp(buf, "linux-write", 11));
    CHECK(close(fd) == 0);
}

int main(int argc, char **argv)
{
    CHECK(argc == 2);
    struct statfs fs;
    CHECK(statfs("/data", &fs) == 0);
    CHECK((unsigned)fs.f_type == 0xf2f52010 && fs.f_blocks > fs.f_bfree);
    CHECK(statfs("/data/missing", &fs) == -1 && errno == ENOENT);
    int linux_file = open("/data/linux.dat", O_RDONLY);
    CHECK(linux_file >= 0);
    char data[12] = {0};
    struct iovec vector[] = {{data, 5}, {data + 5, 6}};
    CHECK(lseek(linux_file, -1, SEEK_SET) == -1 && errno == EINVAL);
    CHECK(readv(linux_file, vector, 2) == 11 && !strcmp(data, "linux-write"));
    CHECK(write(linux_file, "X", 1) < 0 && errno == EBADF);
    CHECK(close(linux_file) == 0);
    writing = !strcmp(argv[1], "writer") && access("/data/ipc", F_OK) != 0;
    if (writing) {
        CHECK(errno == ENOENT);
        CHECK(mkdir("/data/ipc", 0755) == 0);
        operations();
    }
    links();
    mapped_file();
    pthread_t threads[Threads];
    for (unsigned i = 0; i < Threads; ++i)
        CHECK(pthread_create(threads + i, NULL, transfer, (void *)(uintptr_t)i) == 0);
    for (unsigned i = 0; i < Threads; ++i)
        CHECK(pthread_join(threads[i], NULL) == 0);
    DIR *dir = opendir("/data/ipc");
    CHECK(dir);
    unsigned found = 0;
    for (struct dirent *entry; (entry = readdir(dir)); )
        if (!strncmp(entry->d_name, "file", 4) && entry->d_type == DT_REG) ++found;
    CHECK(found == Threads);
    CHECK(fstatfs(dirfd(dir), &fs) == 0 && (unsigned)fs.f_type == 0xf2f52010);
    if (writing) CHECK(fsync(dirfd(dir)) == 0);
    CHECK(closedir(dir) == 0);
    printf("VFS %s %s OK\n", argv[1], writing ? "create" : "verify");
    return 0;
}
