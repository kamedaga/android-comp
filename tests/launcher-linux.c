#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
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

static void check_pages(unsigned char value)
{
    for (size_t i = 0; i < Cow_size; i += 4096)
        CHECK(pages[i] == value);
}

static void child(int writer)
{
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
        CHECK(!syscall(SYS_sched_setscheduler, 0, 1, &priority));
        priority = 0;
        CHECK(!syscall(SYS_sched_setscheduler, 0, 0, &priority));
        CHECK(syscall(SYS_setpriority, 0, getppid(), 5) < 0 && errno == ESRCH);
        CHECK(write(client, command, sizeof(command)-1) == sizeof(command)-1);
        unsigned char response[5];
        CHECK(read(client, response, 5) == 5 && !response[4]);
        unsigned id = (unsigned)response[0] << 24 | (unsigned)response[1] << 16
                      | (unsigned)response[2] << 8 | response[3];
        int group = open("/dev/cpuctl/top-app/cgroup.procs", O_WRONLY);
        char number[16];
        int n = snprintf(number, sizeof(number), "%u", id);
        CHECK(group >= 0 && write(group, number, n) == n && !close(group));
        CHECK(!syscall(SYS_setpriority, 0, id, 5));
        // Keep both sets of private copies live until the sibling has checked its pages.
        CHECK(read(client, response, 1) == 1 && response[0] == '!');
        close(client);
    } else {
        CHECK(syscall(SYS_sched_setscheduler, 0, 1, &priority) < 0 && errno == EPERM);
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
    pid_t pid = fork();
    CHECK(pid >= 0);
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
    pid_t writer = fork();
    CHECK(writer >= 0);
    if (!writer) {
        close(server);
        child(1);
    }
    int connection = accept(server, NULL, NULL);
    CHECK(connection >= 0);
    char request[sizeof(command)-1];
    CHECK(read(connection, request, sizeof(request)) == sizeof(request));
    CHECK(!memcmp(command, request, sizeof(request)));
    pid_t app = fork();
    CHECK(app >= 0);
    if (!app) {
        close(connection);
        close(server);
        child(0);
    }
    unsigned char response[] = {app >> 24, app >> 16, app >> 8, app, 0};
    CHECK(write(connection, response, sizeof(response)) == sizeof(response));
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
