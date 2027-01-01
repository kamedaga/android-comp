#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(e) do { if (!(e)) { printf("FAIL line %d errno %d: %s\n", __LINE__, errno, #e); exit(1); } } while (0)

static const char command[] = "5\n--runtime-args\n--setuid=1000\n--setgid=1000\n"
                              "--seinfo=platform\n--package-name=test.client\n";

static int connect_to(const char *path)
{
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    CHECK(fd >= 0);
    struct sockaddr_un addr = {.sun_family = AF_UNIX};
    strcpy(addr.sun_path, path);
    if (!connect(fd, (void *)&addr, sizeof(addr))) return fd;
    close(fd);
    return -1;
}

// The parent has 24 MiB and each app gets 16 MiB. The source and the
// two concurrent private copies cannot all fit in the parent's budget.
enum { Cow_size = 10 * 1024 * 1024 };
static volatile unsigned char *pages;
static pid_t manager_pid;

static void check_pages(unsigned char value)
{
    for (size_t i = 0; i < Cow_size; i += 4096)
        CHECK(pages[i] == value);
}

static void *record_tid(void *arg)
{
    *(pid_t *)arg = syscall(SYS_gettid);
    return NULL;
}

static void *profile_worker(void *arg)
{
    pid_t tid = syscall(SYS_gettid);
    CHECK(write(*(int *)arg, &tid, sizeof(tid)) == sizeof(tid));
    for (int i = 0; i < 300 && syscall(SYS_getpriority, 0, 0) != 14; ++i) usleep(10000);
    CHECK(syscall(SYS_getpriority, 0, 0) == 14);
    return NULL;
}

static void check_remote_status(unsigned id)
{
    char path[64], text[512] = {0};
    snprintf(path, sizeof(path), "/proc/%u/status", id);
    int fd = open(path, O_RDONLY);
    CHECK(fd >= 0 && read(fd, text, sizeof(text) - 1) > 0 && !close(fd));
    CHECK(strstr(text, "Name:\tprofile app\n"));
    CHECK(strstr(text, "Uid:\t1000\t1000\t1000\t1000\n"));
    CHECK(strstr(text, "Gid:\t1000\t1000\t1000\t1000\n"));
    snprintf(path, sizeof(path), "PPid:\t%d\n", getppid());
    CHECK(strstr(text, path));
}

static void child(int writer, int report)
{
    // Zygote の UID を継承している時点でも、親の送信権限は継承しない。
    if (!writer) CHECK(kill(getppid(), 0) == -1 && errno == EPERM);
    for (size_t i = 0; i < Cow_size; i += 4096) {
        CHECK(pages[i] == 37);
        pages[i] = writer ? 11 : 22;
    }
    uint32_t header[2] = {0x20080522, 0}, caps[6] = {};
    CHECK(syscall(SYS_capget, header, caps) == 0);
    CHECK(caps[3] == (writer ? 16U : 0) && caps[4] == caps[3]);
    CHECK(open("/parent", O_RDONLY) < 0);
    CHECK(open(writer ? "/private" : "/writer", O_RDONLY) < 0);
    int fd = open(writer ? "/writer" : "/private", O_RDONLY);
    CHECK(fd >= 0);
    close(fd);
    CHECK(syscall(SYS_setresgid, 1000, 1000, 1000) == 0);
    CHECK(syscall(SYS_setresuid, 1000, 1000, 1000) == 0 && geteuid() == 1000);
    CHECK(fork() < 0 && errno == EACCES);
    int prop = connect_to("/dev/socket/property_service");
    CHECK((prop >= 0) == writer);
    if (prop >= 0) close(prop);
    int client = connect_to("/dev/socket/zygote");
    CHECK((client >= 0) == writer);
    int priority = 2;
    if (writer) {
        // 2 はこの family に発行されていない。終了済み TID とも区別する。
        CHECK(syscall(SYS_setpriority, 0, 2, 5) < 0 && errno == ESRCH);
        pthread_t worker;
        pid_t tid;
        CHECK(pthread_create(&worker, NULL, record_tid, &tid) == 0);
        CHECK(pthread_join(worker, NULL) == 0 && tid > getpid());
        CHECK(syscall(SYS_setpriority, 0, tid, 5) < 0 && errno == ESRCH);
        CHECK(!syscall(SYS_sched_setscheduler, 0, 1, &priority));
        priority = 0;
        CHECK(!syscall(SYS_sched_setscheduler, 0, 0, &priority));
        CHECK(syscall(SYS_setpriority, 0, getppid(), 5) < 0 && errno == ESRCH);
        CHECK(write(client, command, sizeof(command)-1) == sizeof(command)-1);
        unsigned char response[5];
        CHECK(read(client, response, 5) == 5 && !response[4]);
        unsigned id = (unsigned)response[0] << 24 | (unsigned)response[1] << 16
                      | (unsigned)response[2] << 8 | response[3];
        CHECK(id > (unsigned)tid);
        pid_t target_tid;
        CHECK(read(client, &target_tid, sizeof(target_tid)) == sizeof(target_tid));
        CHECK(target_tid > (pid_t)id);
        check_remote_status(id);
        CHECK(kill(id, 0) == 0 && kill(id, SIGUSR1) == 0);
        int group = open("/dev/cpuctl/top-app/cgroup.procs", O_WRONLY);
        char number[16];
        // A cgroup.procs write accepts a TID but applies to its entire process.
        int n = snprintf(number, sizeof(number), "%d", target_tid);
        CHECK(group >= 0 && write(group, number, n) == n && !close(group));
        CHECK(!syscall(SYS_setpriority, 0, target_tid, 6));
        CHECK(!syscall(SYS_setpriority, 0, id, 5));
        // Keep both sets of private copies live until the sibling has checked its pages.
        CHECK(read(client, response, 1) == 1 && response[0] == '!');
        CHECK(syscall(SYS_setpriority, 0, target_tid, 6) < 0 && errno == ESRCH);
        CHECK(syscall(SYS_setpriority, 0, id, 5) < 0 && errno == ESRCH);
        puts("PASS: read-only process snapshots and remote profile targets.");
        close(client);
    } else {
        CHECK(syscall(SYS_sched_setscheduler, 0, 1, &priority) < 0 && errno == EPERM);
        CHECK(kill(getpid(), 0) == 0);
        CHECK(kill(0, 0) == 0);
        CHECK(kill(-1, 0) == -1 && errno == EPERM);
        CHECK(kill(manager_pid, 0) == -1 && errno == EPERM);
        CHECK(kill(manager_pid, SIGUSR1) == -1 && errno == EPERM);
        CHECK(syscall(SYS_tgkill, manager_pid, manager_pid, SIGUSR1) == -1 && errno == EPERM);
        CHECK(kill(getppid(), SIGCONT) == -1 && errno == EPERM);
        CHECK(!prctl(PR_SET_NAME, "profile app", 0L, 0L, 0L));
        pthread_t worker;
        CHECK(!pthread_create(&worker, NULL, profile_worker, &report));
        siginfo_t info = {0};
        sigset_t mask;
        sigemptyset(&mask);
        sigaddset(&mask, SIGUSR1);
        struct timespec timeout = {4, 0};
        CHECK(sigtimedwait(&mask, &info, &timeout) == SIGUSR1);
        CHECK(info.si_pid == manager_pid && info.si_uid == 1000 && info.si_code == SI_USER);
        CHECK(!pthread_join(worker, NULL));
        puts("PASS: Launcher signal grants for equal UIDs.");
        // Both children use UID 1000. Only the writer may change a sibling.
        CHECK(syscall(SYS_setpriority, 0, getppid(), 5) < 0 && errno == ESRCH);
        for (int i = 0; i < 200 && syscall(SYS_getpriority, 0, 0) != 15; ++i) usleep(10000);
        CHECK(syscall(SYS_getpriority, 0, 0) == 15);
        int group = open("/proc/self/cgroup", O_RDONLY);
        char text[256] = {0};
        CHECK(group >= 0 && read(group, text, sizeof(text) - 1) > 0 && !close(group));
        CHECK(strstr(text, "1:cpu:/top-app\n"));
    }
    check_pages(writer ? 11 : 22);
    _exit(0);
}

static void join(pid_t pid)
{
    int status;
    CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && !WEXITSTATUS(status));
}

static int fixed_child(void)
{
    CHECK(getpid() == 128);
    pid_t pid = fork();
    CHECK(pid == 0 || pid > 128);
    if (!pid) {
        int fd = open("/parent", O_RDONLY);
        CHECK(fd >= 0);
        close(fd);
        CHECK(syscall(SYS_setresgid, 10001, 10001, 10001) == 0);
        CHECK(syscall(SYS_setresuid, 10001, 10001, 10001) == 0 && geteuid() == 10001);
        CHECK(fork() < 0 && errno == EACCES);
        _exit(0);
    }
    join(pid);
    puts("PASS: fixed child grants.");
    return 0;
}

int main(int argc, char **argv)
{
    if (argc == 2 && !strcmp(argv[1], "fixed")) return fixed_child();
    CHECK(getenv("ANDROID_SOCKET_zygote"));
    setbuf(stdout, NULL);
    int server = atoi(getenv("ANDROID_SOCKET_zygote"));
    CHECK(listen(server, 1) == 0);
    pages = mmap(NULL, Cow_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(pages != MAP_FAILED);
    for (size_t i = 0; i < Cow_size; i += 4096) pages[i] = 37;
    sigset_t blocked;
    sigemptyset(&blocked);
    sigaddset(&blocked, SIGUSR1);
    CHECK(!sigprocmask(SIG_BLOCK, &blocked, NULL));
    pid_t writer = fork();
    CHECK(writer == 0 || writer > 128);
    if (!writer) {
        close(server);
        child(1, -1);
    }
    manager_pid = writer;
    int connection = accept(server, NULL, NULL);
    CHECK(connection >= 0);
    char request[sizeof(command)-1];
    CHECK(read(connection, request, sizeof(request)) == sizeof(request));
    CHECK(!memcmp(command, request, sizeof(request)));
    int report[2];
    CHECK(!pipe(report));
    pid_t app = fork();
    CHECK(app >= 0);
    if (!app) {
        close(connection);
        close(server);
        close(report[0]);
        child(0, report[1]);
    }
    unsigned char response[] = {app >> 24, app >> 16, app >> 8, app, 0};
    CHECK(write(connection, response, sizeof(response)) == sizeof(response));
    close(report[1]);
    pid_t target_tid;
    CHECK(read(report[0], &target_tid, sizeof(target_tid)) == sizeof(target_tid));
    close(report[0]);
    CHECK(write(connection, &target_tid, sizeof(target_tid)) == sizeof(target_tid));
    join(app);
    CHECK(write(connection, "!", 1) == 1);
    join(writer);
    check_pages(37);
    CHECK(munmap((void *)pages, Cow_size) == 0);
    puts("PASS: independent app CoW budgets.");
    CHECK(fork() < 0 && errno == EACCES);
    puts("PASS: cross-task profile and priority.");
    puts("PASS: separate grants for same UID.");
    return 0;
}
