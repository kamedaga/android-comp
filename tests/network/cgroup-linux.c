#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <unistd.h>

#define ROOT "/sys/fs/cgroup"
#define GROUP ROOT "/apps/demo"
#define LEAF GROUP "/worker"
#define CHECK(test) do { if (!(test)) return __LINE__; } while (0)

static int matches(const char *name, const char *expected)
{
    char data[128];
    int fd = open(name, O_RDONLY);
    if (fd < 0) return 0;
    ssize_t n = read(fd, data, sizeof(data));
    close(fd);
    return n == (ssize_t)strlen(expected) && !memcmp(data, expected, n);
}

static int move_pid(const char *name, const char *pid)
{
    int fd = open(name, O_WRONLY);
    if (fd < 0) return 0;
    int ok = write(fd, pid, strlen(pid)) == (ssize_t)strlen(pid);
    close(fd);
    return ok;
}

int main(int argc, char **argv)
{
    CHECK(argc == 2);
    CHECK(matches("/proc/self/cgroup", "0::/\n"));
    struct stat path, fd;
    CHECK(!stat("/proc/self/cgroup", &path) && S_ISREG(path.st_mode) && path.st_size == 5);
    int membership = open("/proc/self/cgroup", O_RDONLY);
    CHECK(membership >= 0 && !fstat(membership, &fd));
    CHECK(fd.st_ino == path.st_ino && fd.st_size == path.st_size);
    char data[5];
    CHECK(pread(membership, data, sizeof(data), 0) == sizeof(data) && !memcmp(data, "0::/\n", 5));
    CHECK(lseek(membership, 3, SEEK_SET) == 3 && read(membership, data, sizeof(data)) == 2);
    CHECK(!memcmp(data, "/\n", 2) && !close(membership));
    CHECK(open("/proc/self/cgroup", O_WRONLY) == -1 && errno == EACCES);
    if (!strcmp(argv[1], "ordinary")) {
        CHECK(mkdir(GROUP, 0755) < 0 && errno == EPERM);
        CHECK(open(ROOT "/cgroup.procs", O_WRONLY) < 0 && errno == EACCES);
    } else if (!strcmp(argv[1], "manage")) {
        CHECK(!mkdir(GROUP, 0755) && !mkdir(LEAF, 0755));
        struct statfs fs;
        CHECK(!statfs(ROOT, &fs) && fs.f_type == 0x63677270);
        int dir = open(LEAF, O_RDONLY | O_DIRECTORY);
        CHECK(dir >= 0);
        int procs = openat(dir, "cgroup.procs", O_RDONLY);
        CHECK(procs >= 0 && !close(procs) && !close(dir));
        CHECK(matches(GROUP "/cgroup.events", "populated 0\n"));
        CHECK(move_pid(LEAF "/cgroup.procs", "1\n"));
        CHECK(matches("/proc/1/cgroup", "0::/apps/demo/worker\n"));
        CHECK(matches(LEAF "/cgroup.procs", "1\n"));
        CHECK(matches(GROUP "/cgroup.events", "populated 1\n"));
        CHECK(rmdir(LEAF) < 0 && errno == EBUSY);
        CHECK(move_pid(ROOT "/cgroup.procs", "1"));
        CHECK(move_pid(LEAF "/cgroup.procs", "0"));
        CHECK(matches("/proc/self/cgroup", "0::/apps/demo/worker\n"));
    } else {
        // 前Taskの終了で所属が消え、ディレクトリは管理側が削除するまで残る。
        CHECK(matches(GROUP "/cgroup.events", "populated 0\n"));
        CHECK(!rmdir(LEAF) && !rmdir(GROUP));
    }
    return 0;
}
