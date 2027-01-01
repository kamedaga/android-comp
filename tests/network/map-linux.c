#include <errno.h>
#include <netinet/in.h>
#include <fcntl.h>
#include <linux/bpf.h>
#include <stdint.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <stdio.h>
#include <sys/wait.h>

static int open_map(unsigned flags)
{
    const char *path = "/sys/fs/bpf/netd_shared/map_netd_uid_permission_map";
    union bpf_attr attr = {.pathname = (uintptr_t)path, .file_flags = flags};
    return syscall(SYS_bpf, BPF_OBJ_GET, &attr, sizeof(attr));
}

static int element(int fd, int cmd, uint32_t *key, void *value, unsigned flags)
{
    union bpf_attr attr;
    memset(&attr, 0, sizeof(attr));
    attr.map_fd = fd;
    attr.key = (uintptr_t)key;
    attr.value = (uintptr_t)value;
    attr.flags = flags;
    return syscall(SYS_bpf, cmd, &attr, sizeof(attr));
}

#define CHECK(expr) do { if (!(expr)) return __LINE__; } while (0)

int main(int argc, char **argv)
{
    CHECK(argc == 2);
    if (!strcmp(argv[1], "init")) {
        union bpf_attr create = {.map_type = BPF_MAP_TYPE_ARRAY, .key_size = 4,
                                 .value_size = 4, .max_entries = 8193};
        // The init guest receives 8 MiB. Two 5 MiB arrays cannot coexist.
        union bpf_attr large = create;
        large.max_entries = 5 * 1024 * 1024 / 8;
        for (int round = 0; round < 3; ++round) {
            int owner = syscall(SYS_bpf, BPF_MAP_CREATE, &large, sizeof(large));
            CHECK(owner >= 0);
            uint32_t last = large.max_entries - 1, written = 123, readback = 0;
            CHECK(!element(owner, BPF_MAP_LOOKUP_ELEM, &last, &readback, 0) && !readback);
            CHECK(!element(owner, BPF_MAP_UPDATE_ELEM, &last, &written, 0));
            CHECK(syscall(SYS_bpf, BPF_MAP_CREATE, &large, sizeof(large)) < 0 && errno == ENOMEM);
            CHECK(!element(owner, BPF_MAP_LOOKUP_ELEM, &last, &readback, 0) && readback == written);
            CHECK(!close(owner));
        }
        int array = syscall(SYS_bpf, BPF_MAP_CREATE, &create, sizeof(create));
        CHECK(array >= 0);
        uint32_t key = 8192, value = 42;
        CHECK(!element(array, BPF_MAP_UPDATE_ELEM, &key, &value, 0));
        value = 0;
        CHECK(!element(array, BPF_MAP_LOOKUP_ELEM, &key, &value, 0) && value == 42);
        ++key;
        CHECK(element(array, BPF_MAP_LOOKUP_ELEM, &key, &value, 0) < 0 && errno == ENOENT);
        CHECK(!close(array));
    }
    uint32_t app = 10123, other = 10124, first;
    uint8_t deny = 0, allow = 4, value;
    if (!strcmp(argv[1], "traffic")) {
        const char *path = "/sys/fs/bpf/netd_shared/map_netd_app_uid_stats_map";
        union bpf_attr attr = {.pathname = (uintptr_t)path, .file_flags = BPF_F_RDONLY};
        int fd = syscall(SYS_bpf, BPF_OBJ_GET, &attr, sizeof(attr));
        CHECK(fd >= 0);
        struct {
            uint64_t rx_packets, rx_bytes, tx_packets, tx_bytes;
        } stats = {0};
        CHECK(!element(fd, BPF_MAP_LOOKUP_ELEM, &app, &stats, 0));
        CHECK(stats.rx_packets && stats.tx_packets);
        CHECK(stats.rx_bytes >= 512 * 1024 && stats.tx_bytes >= 512 * 1024);
        return close(fd);
    }
    if (!strcmp(argv[1], "vfs")) {
        const char *path = "/apex/com.android.tethering/etc/bpf/netd_shared";
        CHECK(open("/proc/sys/net/core/bpf_jit_enable", O_RDONLY | O_DIRECTORY) < 0 && errno == ENOTDIR);
        CHECK(open(path, O_WRONLY | O_DIRECTORY) < 0 && errno == EACCES);
        int dir = open(path, O_RDONLY | O_DIRECTORY);
        char entries[256];
        CHECK(dir >= 0 && !syscall(SYS_getdents64, dir, entries, sizeof(entries)));
        return close(dir);
    }
    if (!strcmp(argv[1], "hidden")) {
        CHECK(open_map(BPF_F_RDONLY) == -1 && errno == ENOENT);
        return 0;
    }
    if (!strcmp(argv[1], "reader")) {
        CHECK(open_map(0) == -1 && errno == EACCES);
        int fd = open_map(BPF_F_RDONLY);
        CHECK(fd >= 0);
        CHECK(!element(fd, BPF_MAP_LOOKUP_ELEM, &app, &value, 0) && value == deny);
        CHECK(element(fd, BPF_MAP_UPDATE_ELEM, &app, &allow, 0) == -1 && errno == EPERM);
        int alias = dup(fd);
        CHECK(alias >= 0 && !fcntl(alias, F_GETFD));
        int dir = open("/proc/self/fd", O_DIRECTORY | O_RDONLY);
        CHECK(dir >= 0);
        int group = open("/sys/fs/cgroup", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        CHECK(group >= 0);
        char entries[512];
        pid_t pid = fork();
        CHECK(pid >= 0);
        if (!pid) {
            CHECK(!close(fd));
            char target[128];
            char name[16];
            snprintf(name, sizeof(name), "%d", dir);
            CHECK(readlinkat(dir, name, target, sizeof(target)) == (ssize_t)strlen("/proc/self/fd"));
            CHECK(!memcmp(target, "/proc/self/fd", strlen("/proc/self/fd")));
            CHECK(syscall(SYS_getdents64, dir, entries, sizeof(entries)) > 0);
            CHECK(syscall(SYS_getdents64, group, entries, sizeof(entries)) > 0);
            CHECK(!close(group));
            CHECK(!element(alias, BPF_MAP_LOOKUP_ELEM, &app, &value, 0) && value == deny);
            CHECK(element(alias, BPF_MAP_UPDATE_ELEM, &app, &allow, 0) == -1 && errno == EPERM);
            CHECK(open_map(BPF_F_RDONLY) == -1 && errno == ENOENT);
            return close(alias);
        }
        int status;
        CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && !WEXITSTATUS(status));
        CHECK(!syscall(SYS_getdents64, dir, entries, sizeof(entries)));
        CHECK(!close(dir) && !close(group));
        CHECK(!close(alias) && !element(fd, BPF_MAP_LOOKUP_ELEM, &app, &value, 0));
        return close(fd);
    }
    int fd = open_map(0);
    CHECK(fd >= 0 && fcntl(fd, F_GETFD) == FD_CLOEXEC);
    if (!strcmp(argv[1], "android")) {
        // 常駐するnetdの終了を待たず、試験対象の両フックが接続された時点で進む。
        int root = open("/sys/fs/cgroup", O_DIRECTORY | O_RDONLY);
        CHECK(root >= 0);
        for (int i = 0; i < 2; ++i) {
            union bpf_attr query = {.query = {.target_fd = root,
                .attach_type = i ? BPF_CGROUP_INET4_BIND : BPF_CGROUP_INET_SOCK_CREATE}};
            for (int retry = 0; !query.query.prog_cnt; ++retry) {
                CHECK(retry < 1000);
                CHECK(!syscall(SYS_bpf, BPF_PROG_QUERY, &query, sizeof(query)));
                if (!query.query.prog_cnt) usleep(10000);
            }
        }
        CHECK(!close(root));
        // 配布版netdのattachを変更せず、UIDに加えてbindの拒否も確認する。
        const char *path = "/sys/fs/bpf/netd_shared/map_netd_blocked_ports_map";
        union bpf_attr get = {.pathname = (uintptr_t)path};
        int ports = syscall(SYS_bpf, BPF_OBJ_GET, &get, sizeof(get));
        CHECK(ports >= 0);
        uint32_t port = htons(12345), key = port >> 6;
        uint64_t mask = 1ULL << (port & 63);
        CHECK(!element(ports, BPF_MAP_UPDATE_ELEM, &key, &mask, BPF_ANY));
        CHECK(!close(ports));
        CHECK(!element(fd, BPF_MAP_UPDATE_ELEM, &app, &deny, BPF_NOEXIST));
        CHECK(!element(fd, BPF_MAP_UPDATE_ELEM, &other, &allow, BPF_NOEXIST));
    } else if (!strcmp(argv[1], "init")) {
        int root = open("/sys/fs/cgroup", O_DIRECTORY | O_RDONLY);
        CHECK(root >= 0);
        const char *path = "/sys/fs/bpf/netd_shared/prog_netd_cgroupsock_inet_create";
        union bpf_attr get = {.pathname = (uintptr_t)path};
        int prog = syscall(SYS_bpf, BPF_OBJ_GET, &get, sizeof(get));
        CHECK(prog >= 0);
        union bpf_attr attach = {.target_fd = root, .attach_bpf_fd = prog,
                                 .attach_type = BPF_CGROUP_INET_SOCK_CREATE};
        uint32_t id = 0;
        union bpf_attr query = {.query = {.target_fd = root, .attach_type = BPF_CGROUP_INET_SOCK_CREATE,
                                         .prog_ids = (uintptr_t)&id, .prog_cnt = 1}};
        CHECK(!syscall(SYS_bpf, BPF_PROG_ATTACH, &attach, sizeof(attach)));
        CHECK(!syscall(SYS_bpf, BPF_PROG_QUERY, &query, sizeof(query)) && query.query.prog_cnt == 1 && id);
        CHECK(!syscall(SYS_bpf, BPF_PROG_DETACH, &attach, sizeof(attach)));
        CHECK(!syscall(SYS_bpf, BPF_PROG_QUERY, &query, sizeof(query)) && !query.query.prog_cnt);
        CHECK(!syscall(SYS_bpf, BPF_PROG_ATTACH, &attach, sizeof(attach)));
        close(prog);
        close(root);
        CHECK(!element(fd, BPF_MAP_UPDATE_ELEM, &app, &deny, BPF_NOEXIST));
        CHECK(!element(fd, BPF_MAP_UPDATE_ELEM, &other, &allow, BPF_NOEXIST));
        CHECK(!element(fd, BPF_MAP_GET_NEXT_KEY, NULL, &first, 0));
        uint32_t second;
        CHECK(!element(fd, BPF_MAP_GET_NEXT_KEY, &first, &second, 0));
        CHECK((first == app && second == other) || (first == other && second == app));
        CHECK(element(fd, BPF_MAP_GET_NEXT_KEY, &second, &first, 0) == -1 && errno == ENOENT);
    } else {
        CHECK(!element(fd, BPF_MAP_DELETE_ELEM, &other, NULL, 0));
        CHECK(element(fd, BPF_MAP_LOOKUP_ELEM, &other, &value, 0) == -1 && errno == ENOENT);
        CHECK(!element(fd, BPF_MAP_UPDATE_ELEM, &app, &allow, BPF_EXIST));
        CHECK(!element(fd, BPF_MAP_LOOKUP_ELEM, &app, &value, 0) && value == allow);
    }
    CHECK(!close(fd));
    CHECK(element(fd, BPF_MAP_LOOKUP_ELEM, &app, &value, 0) == -1 && errno == EBADF);
    return 0;
}
