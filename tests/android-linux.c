#define _GNU_SOURCE
#include "binder_test.h"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stddef.h>
#include <sched.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <time.h>
#include <unistd.h>

#define CHECK(e) do { if (!(e)) { printf("FAIL line %d errno %d: %s\n", __LINE__, errno, #e); exit(1); } } while (0)
enum { Area = 128 * 1024 };

static int local_connect(int type, const char *path)
{
    int fd = socket(AF_UNIX, type, 0);
    CHECK(fd >= 0);
    struct sockaddr_un addr = {.sun_family = AF_UNIX};
    strcpy(addr.sun_path, path);
    if (connect(fd, (void *)&addr, sizeof(addr)) == 0) return fd;
    int error = errno;
    close(fd);
    errno = error;
    return -1;
}

static unsigned set_property(const char *name, const char *value)
{
    int fd = local_connect(SOCK_STREAM, "/dev/socket/property_service");
    CHECK(fd >= 0);
    uint32_t cmd = 0x20001, n = strlen(name), v = strlen(value), result;
    struct iovec request[] = {{&cmd,4}, {&n,4}, {(void *)name,n}, {&v,4}, {(void *)value,v}};
    CHECK(writev(fd, request, 5) == 12 + n + v);
    struct pollfd p = {fd, POLLIN, 0};
    CHECK(poll(&p, 1, 0) == 1 && (p.revents & POLLIN));
    int alias = dup(fd);
    CHECK(alias >= 0 && read(alias, &result, 1) == 1);
    CHECK(read(fd, (char *)&result + 1, 3) == 3);
    CHECK(read(fd, &result, 4) == 0);
    close(fd);
    close(alias);
    return result;
}

static const char command[] = "5\n--runtime-args\n--setuid=10001\n--setgid=10002\n"
                              "--seinfo=platform\n--package-name=test.client\n";
static const unsigned char response[] = {0, 0, 4, 210, 0};

static void check_suspend(int effective, int permitted)
{
    uint32_t header[2] = {0x20080522, 0}, caps[6] = {};
    CHECK(syscall(SYS_capget, header, caps) == 0);
    CHECK(caps[3] == (effective ? 16U : 0) && caps[4] == (permitted ? 16U : 0));
}

static void mount_storage(void)
{
    CHECK(geteuid() == 0);
    CHECK(open("/storage/fixture", O_RDONLY) < 0);
    CHECK(unshare(CLONE_NEWNS) == 0);
    CHECK(mount(NULL, "/", NULL, MS_SLAVE | MS_REC, NULL) == 0);
    CHECK(mount("/mnt/user/0", "/storage", NULL, MS_BIND | MS_REC, NULL) == 0);
    struct stat mount_point;
    CHECK(stat("/storage", &mount_point) == 0 && mount_point.st_mode == (S_IFDIR | 0710));
    CHECK(mount_point.st_uid == 2000 && mount_point.st_gid == 9997);
    int fd = open("/storage/fixture", O_RDONLY);
    CHECK(fd >= 0);
    close(fd);
    fd = open("/proc/mounts", O_RDONLY);
    char mounts[512] = {0};
    CHECK(fd >= 0 && read(fd, mounts, sizeof(mounts)-1) > 0);
    CHECK(strstr(mounts, "/mnt/user/0 /storage ") && strstr(mounts, "tmpfs /data "));
    close(fd);
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        check_suspend(1, 1);
        CHECK(open("/storage/fixture", O_RDONLY) >= 0);
        CHECK(local_connect(SOCK_STREAM, "/dev/socket/property_service") < 0);
        _exit(0);
    }
    int status;
    CHECK(waitpid(pid, &status, 0) == pid && status == 0);
    puts("PASS: private storage bind and mount table.");
}

static void transfer_fixture(int stream, int sending)
{
    char c = 'F';
    struct iovec v = {&c, 1};
    union { struct cmsghdr alignment; char bytes[CMSG_SPACE(sizeof(int))]; } control = {0};
    struct msghdr msg = {.msg_iov = &v, .msg_iovlen = 1,
                         .msg_control = control.bytes, .msg_controllen = sizeof(control.bytes)};
    struct cmsghdr *h = CMSG_FIRSTHDR(&msg);
    int fd;
    if (sending) {
        fd = open("/system/build.prop", O_RDONLY);
        CHECK(fd >= 0);
        h->cmsg_level = SOL_SOCKET;
        h->cmsg_type = SCM_RIGHTS;
        h->cmsg_len = CMSG_LEN(sizeof(fd));
        memcpy(CMSG_DATA(h), &fd, sizeof(fd));
        CHECK(sendmsg(stream, &msg, 0) == 1);
    } else {
        CHECK(recvmsg(stream, &msg, MSG_CMSG_CLOEXEC) == 1 && c == 'F');
        CHECK(CMSG_FIRSTHDR(&msg) && h->cmsg_level == SOL_SOCKET && h->cmsg_type == SCM_RIGHTS);
        memcpy(&fd, CMSG_DATA(h), sizeof(fd));
        char data[3];
        CHECK(fcntl(fd, F_GETFD) == FD_CLOEXEC && read(fd, data, 3) == 3 && !memcmp(data, "ro.", 3));
    }
    close(fd);
}

static void check_large_memfd(void)
{
    const size_t size = 4 * 1024 * 1024;
    int fd = memfd_create("shared-cache", MFD_CLOEXEC);
    CHECK(fd >= 0 && ftruncate(fd, size) == 0);
    unsigned char *rw = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    const unsigned char *ro = mmap(NULL, size, PROT_READ, MAP_SHARED, fd, 0);
    CHECK(rw != MAP_FAILED && ro != MAP_FAILED);
    CHECK(close(fd) == 0);
    CHECK(ro[0] == 0 && rw[size - 1] == 0);
    rw[0] = 1;
    rw[size - 1] = 2;
    CHECK(munmap(rw, size) == 0);
    CHECK(ro[0] == 1 && ro[size - 1] == 2);
    CHECK(munmap((void *)ro, size) == 0);
}

static void writer(void)
{
    check_large_memfd();
    int memory = memfd_create("ashmem", MFD_ALLOW_SEALING);
    CHECK(memory >= 0 && ftruncate(memory, 4096) == 0);
    CHECK(ioctl(memory, 0x7704) == 4096);
    CHECK(ftruncate(memory, 8192) == 0 && ioctl(memory, 0x7704) == 8192);
    close(memory);
    mount_storage();
    CHECK(!getenv("CAPCOMP_SOCKET"));
    CHECK(getenv("ANDROID_SOCKET_zygote") && getenv("ANDROID_SOCKET_lmkd"));
    int server = atoi(getenv("ANDROID_SOCKET_zygote"));
    int lmkd = atoi(getenv("ANDROID_SOCKET_lmkd"));
    CHECK(listen(server, 2) == 0 && listen(lmkd, 1) == 0);
    CHECK(set_property("ro.capcomp.fixture", "changed") == 0xb);
    int attr = open("/proc/thread-self/attr/fscreate", O_WRONLY);
    char label[] = "u:object_r:local:s0";
    CHECK(attr >= 0 && write(attr, label, sizeof(label)) == sizeof(label));
    CHECK(mkdir("/data/local/tmp/shared", 0755) == 0);
    CHECK(write(attr, "", 0) == 0);
    close(attr);
    CHECK(setxattr("/data/local/tmp/shared", "user.probe", "yes", 3, 0) == 0);
    puts("PASS: control sockets and read-only property.");
    int client = accept(server, NULL, NULL);
    CHECK(client >= 0);
    char c;
    char request[sizeof(command)-1];
    for (size_t used = 0; used < sizeof(request);) {
        ssize_t n = read(client, request + used, sizeof(request) - used);
        CHECK(n > 0);
        used += n;
    }
    CHECK(!memcmp(request, command, sizeof(request)));
    CHECK(write(client, response, sizeof(response)) == sizeof(response));
    usleep(50000);
    CHECK(set_property("sys.capcomp.test", "updated-value") == 0);
    CHECK(read(client, &c, 1) == 1 && c == 'C');
    transfer_fixture(client, 1);
    transfer_fixture(client, 0);
    CHECK(read(client, &c, 1) == 0);
    close(client);
    client = accept(lmkd, NULL, NULL);
    CHECK(client >= 0 && read(client, &c, 1) == 1 && c == 'F');
    usleep(50000);
    CHECK(set_property("sys.capcomp.test", "child-value") == 0);
    CHECK(read(client, &c, 1) == 1 && c == 'D');
    close(client);
    close(server);
    close(lmkd);
    puts("PASS: property service and descriptor aliases.");
}

static void vfs(void)
{
    char reply[128] = {};
    CHECK(getxattr("/data/local/tmp/shared", "user.probe", reply, sizeof(reply)) == 3);
    CHECK(!strcmp(reply, "yes"));
    CHECK(getxattr("/data/local/tmp/shared", "security.selinux", reply, sizeof(reply)) > 0);
    CHECK(!strcmp(reply, "u:object_r:local:s0"));
    CHECK(open("/storage/fixture", O_RDONLY) < 0);
    CHECK(unshare(CLONE_NEWNS) < 0 && errno == EPERM);
    int fd = openat(AT_FDCWD, "/sys/fs/selinux/access", O_RDWR);
    CHECK(fd >= 0);
    char request[] = "u:r:client:s0 u:object_r:test:s0 7 1";
    CHECK(write(fd, request, sizeof(request)-1) == sizeof(request)-1);
    int other = open("/sys/fs/selinux/access", O_RDWR);
    CHECK(other >= 0 && read(other, reply, sizeof(reply)) == 0);
    char unknown[] = "u:r:client:s0 u:object_r:other:s0 7 1";
    CHECK(write(other, unknown, sizeof(unknown)-1) == sizeof(unknown)-1);
    CHECK(read(other, reply, 2) == 2 && !memcmp(reply, "0 ", 2));
    CHECK(read(fd, reply, sizeof(reply)) > 0 && !strncmp(reply, "5 ffffffff ", 11));
    CHECK(read(other, reply, 8) == 8 && !memcmp(reply, "ffffffff", 8));
    CHECK(write(other, "invalid", 7) < 0 && errno == EINVAL);
    close(other);
    close(fd);
    struct statfs info;
    CHECK(statfs("/sys/fs/selinux", &info) == 0 && (uint32_t)info.f_type == 0xf97cff8c);
    CHECK(open("/dev/binder", O_RDWR) < 0 && errno == EACCES);
    puts("PASS: shared directories, SELinux access and Binder registration.");
}

static void send_log(int fd, int id, int priority, const char *tag, const char *message)
{
    unsigned char header[12] = {[0] = id, [11] = priority};
    struct iovec vectors[] = {
        {header, sizeof header}, {(void *)tag, strlen(tag)+1}, {(void *)message, strlen(message)+1}
    };
    struct msghdr msg = {.msg_iov = vectors, .msg_iovlen = 3};
    CHECK(sendmsg(fd, &msg, 0) == (long)(sizeof header + strlen(tag) + strlen(message) + 2));
}

static void log_packet(int fd, const char *message)
{
    send_log(fd, 0, message[0] == '!' ? 3 : 4, "probe", message);
}

static void wait_update(uint32_t *area, uint32_t previous, const char *value)
{
    struct timespec timeout = {2, 0};
    int wakes = 0;
    while (__atomic_load_n(area + 1, __ATOMIC_ACQUIRE) == previous) {
        long rc = syscall(SYS_futex, area + 1, 0, previous, &timeout, NULL, 0);
        CHECK(!rc || errno == EAGAIN);
        if (!rc) ++wakes;
    }
    CHECK(wakes && memmem(area, Area, value, strlen(value)));
}

static void log_and_fork(uint32_t *area, int stream)
{
    int fd = local_connect(SOCK_DGRAM, "/dev/socket/logdw");
    CHECK(fd >= 0);
    log_packet(fd, "!parent-debug");
    log_packet(fd, "parent-log");
    int prop = open("/system/build.prop", O_RDONLY);
    CHECK(prop >= 0);
    const char *view = mmap(NULL, 4096, PROT_READ, MAP_SHARED, prop, 0);
    CHECK(view != MAP_FAILED);
    int ready[2];
    CHECK(pipe(ready) == 0);
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        log_packet(fd, "!child-debug");
        log_packet(fd, "child-log");
        struct sockaddr_un peer;
        socklen_t size = sizeof(peer);
        CHECK(getpeername(stream, (void *)&peer, &size) == 0);
        CHECK(!strcmp(peer.sun_path, "/dev/socket/zygote"));
        char go;
        close(ready[1]);
        CHECK(read(ready[0], &go, 1) == 1);
        close(ready[0]);
        // 親の close と unmap の後に、子が FD と共有写像を初めて読む。
        char prefix[3];
        CHECK(read(prop, prefix, sizeof prefix) == 3 && !memcmp(prefix, "ro.", 3));
        CHECK(close(prop) == 0 && !memcmp(view, "ro.", 3));
        CHECK(munmap((void *)view, 4096) == 0);
        CHECK(write(stream, "C", 1) == 1);
        transfer_fixture(stream, 0);
        transfer_fixture(stream, 1);
        close(stream);
        puts("PASS: connected cross-task socket survived fork.");
        int client = local_connect(SOCK_SEQPACKET, "/dev/socket/lmkd");
        CHECK(client >= 0);
        uint32_t previous = __atomic_load_n(area + 1, __ATOMIC_ACQUIRE);
        CHECK(write(client, "F", 1) == 1);
        wait_update(area, previous, "child-value");
        CHECK(write(client, "D", 1) == 1);
        close(client);
        CHECK(open("/dev/binder", O_RDWR) < 0 && errno == EACCES);
        _exit(0);
    }
    close(stream);
    close(ready[0]);
    CHECK(close(prop) == 0 && munmap((void *)view, 4096) == 0);
    CHECK(write(ready[1], "G", 1) == 1);
    close(ready[1]);
    int status;
    CHECK(waitpid(pid, &status, 0) == pid && status == 0);
    struct sockaddr addr = {.sa_family = AF_UNSPEC};
    CHECK(!connect(fd, &addr, sizeof(addr)));
    CHECK(write(fd, "x", 1) < 0 && errno == EDESTADDRREQ);
    close(fd);
    puts("PASS: three modules, fork, logdw and disconnect.");
}

static void abstract_socket(void)
{
    // パスと同じ文字列でも先頭NULを含む名前は通常のAF_UNIXとして扱う。
    struct sockaddr_un addr = {.sun_family = AF_UNIX, .sun_path = "\0/dev/socket/logdw"};
    socklen_t length = offsetof(struct sockaddr_un, sun_path) + sizeof("\0/dev/socket/logdw") - 1;
    int server = socket(AF_UNIX, SOCK_DGRAM, 0);
    int client = socket(AF_UNIX, SOCK_DGRAM, 0);
    CHECK(server >= 0 && client >= 0);
    CHECK(bind(server, (void *)&addr, length) == 0);
    CHECK(connect(client, (void *)&addr, length) == 0);
    char c;
    CHECK(write(client, "x", 1) == 1 && read(server, &c, 1) == 1 && c == 'x');
    close(server);
    close(client);
    puts("PASS: abstract socket uses Linux transport.");
}

static void reader(void)
{
    abstract_socket();
    CHECK(local_connect(SOCK_STREAM, "/dev/socket/property_service") < 0);
    int fd = open("/dev/__properties__", O_RDONLY);
    CHECK(fd >= 0);
    uint32_t *area = mmap(NULL, Area, PROT_READ, MAP_SHARED, fd, 0);
    CHECK(area != MAP_FAILED && area[2] == 0x504f5250);
    CHECK(memmem(area, Area, "initial-value", 13));
    close(fd);
    uint32_t previous = __atomic_load_n(area + 1, __ATOMIC_ACQUIRE);
    int socket = -1;
    for (int i = 0; socket < 0 && i < 100; ++i) {
        socket = local_connect(SOCK_STREAM, "/dev/socket/zygote");
        if (socket < 0) usleep(10000);
    }
    CHECK(socket >= 0 && write(socket, command, 6) == 6);
    CHECK(write(socket, command + 6, sizeof(command)-7) == sizeof(command)-7);
    unsigned char buf[sizeof(response)];
    CHECK(read(socket, buf, 2) == 2 && read(socket, buf+2, 3) == 3);
    CHECK(!memcmp(buf, response, sizeof(response)));
    wait_update(area, previous, "updated-value");
    vfs();
    log_and_fork(area, socket);
    munmap(area, Area);
    puts("PASS: cross-task property mapping and futex notification.");
}

static void check_ids(int which, unsigned real, unsigned effective, unsigned saved)
{
    unsigned a, b, c;
    CHECK(syscall(which, &a, &b, &c) == 0);
    CHECK(a == real && b == effective && c == saved);
}

static void check_saved_ids(void)
{
    check_suspend(1, 1);
    CHECK(syscall(SYS_setresgid, -1, 1234, -1) == 0);
    CHECK(syscall(SYS_setresuid, -1, 1234, -1) == 0);
    check_ids(SYS_getresuid, 0, 1234, 0);
    check_ids(SYS_getresgid, 0, 1234, 0);
    check_suspend(0, 1);
    CHECK(syscall(SYS_setresuid, -1, 9999, -1) < 0 && errno == EPERM);
    check_ids(SYS_getresuid, 0, 1234, 0);
    CHECK(syscall(SYS_setresuid, -1, 0, -1) == 0);
    CHECK(syscall(SYS_setresgid, -1, 0, -1) == 0);
    check_suspend(1, 1);
    puts("PASS: saved IDs and suspend capability.");
}

static void *binder_buffer(int fd)
{
    uint32_t max_threads = 0;
    CHECK(fd >= 0 && ioctl(fd, BINDER_SET_MAX_THREADS, &max_threads) == 0);
    void *buffer = mmap(NULL, 128 * 1024, PROT_READ, MAP_PRIVATE, fd, 0);
    CHECK(buffer != MAP_FAILED);
    return buffer;
}

static void app_transaction(int ready)
{
    int fd = open("/dev/binder", O_RDWR | O_CLOEXEC);
    void *buffer = binder_buffer(fd);
    char go;
    CHECK(read(ready, &go, 1) == 1);
    close(ready);
    struct binder_transaction_data reply;
    pid_t pid = getpid();
    CHECK(call(fd, BC_TRANSACTION, 0, 47, 0, &pid, sizeof(pid), NULL, 0, &reply, NULL) == BR_REPLY);
    CHECK(reply.data_size == sizeof(pid) && !memcmp((void *)(uintptr_t)reply.data.ptr.buffer, &pid, sizeof(pid)));
    free_buffer(fd, reply);
    CHECK(!munmap(buffer, 128 * 1024) && !close(fd));
}

static void receive_app(int fd, int ready, pid_t pid)
{
    void *buffer = binder_buffer(fd);
    struct flat_binder_object context = {.hdr.type = BINDER_TYPE_BINDER};
    CHECK(ioctl(fd, BINDER_SET_CONTEXT_MGR_EXT, &context) == 0);
    uint32_t enter = BC_ENTER_LOOPER;
    exchange(fd, &enter, sizeof(enter), NULL, 0);
    CHECK(write(ready, "G", 1) == 1);
    close(ready);
    unsigned char bytes[256];
    struct binder_transaction_data request;
    size_t size = exchange(fd, NULL, 0, bytes, sizeof(bytes));
    CHECK(events(fd, bytes, size, &request, NULL) == BR_TRANSACTION);
    CHECK(request.sender_pid == pid && request.sender_euid == 10001 && request.code == 47);
    CHECK(request.data_size == sizeof(pid) && !memcmp((void *)(uintptr_t)request.data.ptr.buffer, &pid, sizeof(pid)));
    free_buffer(fd, request);
    call(fd, BC_REPLY, 0, 0, 0, &pid, sizeof(pid), NULL, 0, NULL, NULL);
    CHECK(!munmap(buffer, 128 * 1024) && !close(fd));
    puts("PASS: Launcher credentials on Binder RPC.");
}

static void *app_thread(void *argument)
{
    CHECK(getpid() == *(pid_t *)argument && syscall(SYS_gettid) != getpid());
    CHECK(getuid() == 10001 && getgid() == 10002);
    check_suspend(0, 0);
    return argument;
}

static void app_storage(void)
{
    struct stat st;
    CHECK(unshare(CLONE_NEWNS) == 0);
    CHECK(mount("tmpfs", "/data/data", "tmpfs", MS_NOSUID|MS_NODEV|MS_NOEXEC,
                "uid=0,gid=0,mode=0751") < 0 && errno == EPERM);
    check_saved_ids();
    int manager = open("/dev/binder", O_RDWR);
    CHECK(manager >= 0);
    // 外部デバイスの継承に失敗した後も、同じ発行元で次の子を起動できる。
    CHECK(fork() == -1 && errno == EOPNOTSUPP);
    CHECK(waitpid(-1, NULL, WNOHANG) == -1 && errno == ECHILD);
    CHECK(fcntl(manager, F_SETFD, FD_CLOEXEC) == 0);
    int ready[2];
    CHECK(pipe(ready) == 0);
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        close(ready[1]);
        CHECK(geteuid() == 0 && getppid() == 1);
        check_suspend(0, 0);
        CHECK(open("/dev/binder", O_RDWR) < 0 && errno == EACCES);
        CHECK(!getenv("CAPCOMP_COMPACT_LOG"));
        int log = local_connect(SOCK_DGRAM, "/dev/socket/logdw");
        CHECK(log >= 0);
        log_packet(log, "!app-debug");
        log_packet(log, "app-log");
        close(log);
        CHECK(unshare(CLONE_NEWNS) == 0);
        const char *paths[] = {"/data/data", "/data/user", "/data/user_de",
                               "/data/misc/profiles/cur", "/data/misc/profiles/ref"};
        char context[64];
        CHECK(getxattr("/data/user", "security.selinux", context, sizeof(context)) > 0);
        CHECK(!strcmp(context, "u:object_r:system_userdir_file:s0"));
        CHECK(mkdir("/data/data/hidden", 0700) == 0);
        for (unsigned i = 0; i < sizeof(paths)/sizeof(*paths); ++i)
            CHECK(mount("tmpfs", paths[i], "tmpfs", MS_NOSUID|MS_NODEV|MS_NOEXEC, "uid=0,gid=0,mode=0751") == 0);
        CHECK(stat("/data/data/hidden", &st) < 0 && errno == ENOENT);
        CHECK(symlink("/data/data", "/data/user/0") == 0);
        CHECK(symlinkat("/data/data", AT_FDCWD, "/data/user/0") < 0 && errno == EEXIST);
        CHECK(lstat("/data/user/0", &st) == 0 && S_ISLNK(st.st_mode) && st.st_size == 10);
        char target[32] = {};
        CHECK(readlink("/data/user/0", target, sizeof(target)) == 10 && !strcmp(target, "/data/data"));
        CHECK(stat("/data/user/0", &st) == 0 && S_ISDIR(st.st_mode));
        CHECK(mkdir("/data/user_de/0", 0700) == 0);
        CHECK(mkdir("/data/user_de/0/test.client", 0700) == 0);
        CHECK(mkdir("/data/user/0/test.client", 0700) == 0);
        CHECK(mount("/data_mirror/data_de/null/0/wrong", "/data/user_de/0/test.client", NULL, MS_BIND|MS_REC, NULL) < 0);
        CHECK(mount("/data_mirror/data_de/null/0/test.client", "/data/user_de/0/test.client", NULL, MS_BIND|MS_REC, NULL) == 0);
        CHECK(mount("/data_mirror/data_ce/null/0/test.client", "/data/user/0/test.client", NULL, MS_BIND|MS_REC, NULL) == 0);
        CHECK(syscall(SYS_setresuid, 10001, 10001, 10001) < 0 && errno == EPERM);
        CHECK(syscall(SYS_setgid, 10002) < 0 && errno == EPERM);
        CHECK(syscall(SYS_setresgid, -1, 10002, -1) < 0 && errno == EPERM);
        CHECK(syscall(SYS_setresgid, 10003, 10003, 10003) < 0 && errno == EPERM);
        check_ids(SYS_getresgid, 0, 0, 0);
        CHECK(syscall(SYS_setresgid, 10002, 10002, 10002) == 0);
        CHECK(syscall(SYS_setresgid, 10002, 10002, 10002) < 0 && errno == EPERM);
        CHECK(syscall(SYS_setresuid, 10003, 10003, 10003) < 0 && errno == EPERM);
        check_ids(SYS_getresuid, 0, 0, 0);
        check_ids(SYS_getresgid, 10002, 10002, 10002);
        CHECK(open("/dev/binder", O_RDWR) < 0 && errno == EACCES);
        CHECK(syscall(SYS_setresuid, 10001, 10001, 10001) == 0);
        CHECK(getuid() == 10001 && getgid() == 10002);
        CHECK(syscall(SYS_setresuid, -1, 10001, -1) == 0);
        CHECK(syscall(SYS_setuid, 0) < 0 && errno == EPERM);
        CHECK(fork() < 0 && errno == EACCES);
        pthread_t worker;
        pid_t self = getpid();
        void *reply;
        CHECK(pthread_create(&worker, NULL, app_thread, &self) == 0);
        CHECK(pthread_join(worker, &reply) == 0 && reply == &self);
        puts("PASS: app thread shares identity without process creation.");
        app_transaction(ready[0]);
        CHECK(stat("/data/user_de/0/test.client", &st) == 0 && st.st_uid == 10001);
        CHECK(stat("/data/user/0/test.client", &st) == 0 && st.st_uid == 10001);
        int fd = open("/data/user/0/test.client/msg", O_CREAT|O_RDWR, 0600);
        CHECK(fd >= 0 && write(fd, "ok", 2) == 2);
        close(fd);
        CHECK(stat("/data/data/test.client/msg", &st) == 0 && st.st_size == 2);
        CHECK(stat("/data/user_de/0/test.client/msg", &st) < 0 && errno == ENOENT);
        puts("PASS: private tmpfs, user symlink and CE/DE mounts.");
        _exit(0);
    }
    close(ready[0]);
    receive_app(manager, ready[1], pid);
    int status;
    CHECK(waitpid(pid, &status, 0) == pid && status == 0);
    check_suspend(1, 1);
    check_ids(SYS_getresuid, 0, 0, 0);
    CHECK(stat("/data/user/0/test.client/msg", &st) < 0);
}

static void boot_log(void)
{
    int fd = local_connect(SOCK_DGRAM, "/dev/socket/logdw");
    CHECK(fd >= 0);
    log_packet(fd, "boot-filtered");
    send_log(fd, 0, 4, "Zygote", "boot-visible");
    send_log(fd, 0, 7, "probe", "boot-fatal");
    send_log(fd, 4, 6, "probe", "boot-crash");
    close(fd);
}

static void check_profiles(void)
{
    int priority = 1, value = -1;
    CHECK(!syscall(SYS_sched_setscheduler, 0, SCHED_FIFO, &priority));
    CHECK(syscall(SYS_sched_getscheduler, 0) == SCHED_FIFO);
    CHECK(!syscall(SYS_sched_getparam, 0, &value) && value == 1);
    priority = 100;
    CHECK(syscall(SYS_sched_setparam, 0, &priority) < 0 && errno == EINVAL);
    priority = 0;
    CHECK(!syscall(SYS_sched_setscheduler, 0, SCHED_OTHER, &priority));
    CHECK(syscall(SYS_sched_getscheduler, 0) == SCHED_OTHER);
    struct statfs fs;
    CHECK(!statfs("/dev/cpuset", &fs) && fs.f_type == 0x27e0eb);
    int nested = open("/dev/cpuset/application/performance/tasks", O_WRONLY);
    CHECK(nested >= 0 && write(nested, "0", 1) == 1 && !close(nested));
    int dir = open("/dev/cpuset/system-background", O_DIRECTORY | O_RDONLY);
    CHECK(dir >= 0);
    int fd = openat(dir, "tasks", O_WRONLY);
    CHECK(fd >= 0 && write(fd, "0", 1) == 1 && !close(fd) && !close(dir));
    fd = open("/dev/cpuctl/top-app/cgroup.procs", O_WRONLY);
    CHECK(fd >= 0 && write(fd, "0\n", 2) == 2);
    CHECK(write(fd, "9x", 2) < 0 && errno == EINVAL);
    CHECK(write(fd, "999999", 6) < 0 && errno == ESRCH && !close(fd));
    fd = open("/proc/thread-self/cgroup", O_RDONLY);
    char buf[256] = {0};
    CHECK(fd >= 0 && read(fd, buf, sizeof(buf)-1) > 0 && !close(fd));
    CHECK(strstr(buf, "1:cpu:/top-app\n") && strstr(buf, "2:cpuset:/system-background\n"));
    CHECK(open("/dev/cpuset/invalid/tasks", O_WRONLY) < 0 && errno == ENOENT);
    CHECK(!prctl(PR_SET_TIMERSLACK, 40000000UL, 0UL, 0UL, 0UL));
    CHECK(prctl(PR_GET_TIMERSLACK, 0UL, 0UL, 0UL, 0UL) == 40000000);
    snprintf(buf, sizeof(buf), "/proc/%ld/timerslack_ns", syscall(SYS_gettid));
    fd = open(buf, O_RDWR);
    CHECK(fd >= 0 && read(fd, buf, 9) == 9 && !memcmp(buf, "40000000\n", 9));
    CHECK(write(fd, "50000", 5) == 5 && !close(fd));
    CHECK(prctl(PR_GET_TIMERSLACK, 0UL, 0UL, 0UL, 0UL) == 50000);
}

static void legacy(void)
{
    check_profiles();
    const char *names[] = {"zygote", "usap_pool_primary", "dnsproxyd", "fwmarkd", "lmkd"};
    for (unsigned i = 0; i < sizeof(names)/sizeof(*names); ++i) {
        char key[64];
        snprintf(key, sizeof(key), "ANDROID_SOCKET_%s", names[i]);
        CHECK(getenv(key) && listen(atoi(getenv(key)), 1) == 0);
    }
    int fd = local_connect(SOCK_DGRAM, "/dev/socket/logdw");
    CHECK(fd >= 0);
    log_packet(fd, "profile-groups-and-timer-slack");
    log_packet(fd, "legacy-options");
    close(fd);
}

int main(int argc, char **argv)
{
    setbuf(stdout, NULL);
    CHECK(argc == 2);
    if (!strcmp(argv[1], "boot")) boot_log();
    else if (!strcmp(argv[1], "legacy")) legacy();
    else if (!strcmp(argv[1], "app")) app_storage();
    else if (!strcmp(argv[1], "writer")) writer();
    else reader();
    return 0;
}
