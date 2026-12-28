#define _GNU_SOURCE
#include <sys/syscall.h>
#include <errno.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <stdbool.h>
#include <pthread.h>
#include <poll.h>
#include <sys/epoll.h>
#include <fcntl.h>
#include <linux/android/binder.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

// 末尾の端数とページ境界を含め、往復の全バイトを照合する。
static unsigned char bulk[64 * 1024 + 3];

#include "binder_test.h"

static void ref(int fd, uint32_t command, uint32_t handle)
{
    struct Ref_command request = {command, handle};
    exchange(fd, &request, sizeof(request), NULL, 0);
}

static void get_objects(struct binder_transaction_data data, struct flat_binder_object objects[2])
{
    require(data.data_size == 2 * sizeof(*objects) && data.offsets_size == 2 * sizeof(binder_size_t),
            "two objects");
    binder_size_t offsets[2];
    memcpy(offsets, (void *)(uintptr_t)data.data.ptr.offsets, sizeof(offsets));
    require(offsets[0] == 0 && offsets[1] == sizeof(*objects), "object offsets");
    memcpy(objects, (void *)(uintptr_t)data.data.ptr.buffer, 2 * sizeof(*objects));
}

static const binder_size_t node_offsets[2] = {0, sizeof(struct flat_binder_object)};

static void manager(int fd)
{
    struct flat_binder_object context = {.hdr.type = BINDER_TYPE_BINDER};
    require(ioctl(fd, BINDER_SET_CONTEXT_MGR_EXT, &context) == 0, "context manager");
    uint32_t enter = BC_ENTER_LOOPER;
    exchange(fd, &enter, sizeof(enter), NULL, 0);
    struct flat_binder_object nodes[2];
    bool registered = false;
    unsigned fetched = 0;
    while (fetched < 2) {
        unsigned char reply[256];
        size_t bytes = exchange(fd, NULL, 0, reply, sizeof(reply));
        struct binder_transaction_data request;
        require(events(fd, reply, bytes, &request, NULL) == BR_TRANSACTION
                && request.sender_euid == 1000 && request.sender_pid == 101
                && request.target.ptr == 0, "manager credential and request");
        if (request.code == 8) {
            require(!registered, "register once");
            get_objects(request, nodes);
            for (unsigned i = 0; i < 2; ++i) {
                require(nodes[i].hdr.type == BINDER_TYPE_HANDLE && nodes[i].handle, "remote node");
                ref(fd, BC_ACQUIRE, nodes[i].handle);
                ref(fd, BC_INCREFS, nodes[i].handle);
            }
            require(nodes[0].handle != nodes[1].handle, "distinct handles");
            struct binder_transaction_data nested;
            for (size_t i = 0; i < sizeof(bulk); ++i)
                bulk[i] = (unsigned char)(i * 31 + i / 4096);
            require(call(fd, BC_TRANSACTION, nodes[0].handle, 10, 0, bulk, sizeof(bulk), NULL, 0, &nested, NULL)
                    == BR_REPLY && nested.data_size == sizeof(bulk)
                    && !memcmp(bulk, (void *)(uintptr_t)nested.data.ptr.buffer, sizeof(bulk)), "large nested callback");
            puts("PASS: Large Binder transaction and reply.");
            free_buffer(fd, nested);
            registered = true;
            free_buffer(fd, request);
            uint64_t value = 42;
            call(fd, BC_REPLY, 0, 0, 0, &value, sizeof(value), NULL, 0, NULL, NULL);
        } else {
            require(request.code == 9, "lookup");
            free_buffer(fd, request);
            if (!registered) {
                int32_t retry = -EAGAIN;
                call(fd, BC_REPLY, 0, 0, TF_STATUS_CODE, &retry, sizeof(retry), NULL, 0, NULL, NULL);
                continue;
            }
            struct flat_binder_object sent[2] = {nodes[0], nodes[1]};
            if (fetched)
                sent[0].hdr.type = BINDER_TYPE_WEAK_HANDLE;
            call(fd, BC_REPLY, 0, 0, 0, sent, sizeof(sent), node_offsets, 2, NULL, NULL);
            ++fetched;
        }
    }
    for (unsigned i = 0; i < 2; ++i) {
        ref(fd, BC_RELEASE, nodes[i].handle);
        ref(fd, BC_DECREFS, nodes[i].handle);
    }
    puts("PASS: Direct Binder RPC with capability credentials.");
}

// 先行onewayのbufferを親が保持している間、同じnodeの次のonewayは届かない。
// 別node宛ての同期呼出しだけをpool側で受け取る。
static void *pool_worker(void *arg)
{
    int fd = *(int *)arg;
    uint32_t command = BC_REGISTER_LOOPER;
    unsigned char reply[256];
    size_t n = exchange(fd, &command, sizeof(command), reply, sizeof(reply));
    struct binder_transaction_data request;
    require(events(fd, reply, n, &request, NULL) == BR_TRANSACTION
            && request.code == 22 && request.target.ptr == 0x2000 && request.cookie == 0x2008
            && request.data_size == sizeof(struct flat_binder_object)
            && request.offsets_size == sizeof(binder_size_t), "second node route");
    struct flat_binder_object local;
    memcpy(&local, (void *)(uintptr_t)request.data.ptr.buffer, sizeof(local));
    require(local.hdr.type == BINDER_TYPE_BINDER && local.binder == 0x1000
            && local.cookie == 0x1008, "reference returned to node owner");
    free_buffer(fd, request);
    uint64_t value = 42;
    call(fd, BC_REPLY, 0, 0, 0, &value, sizeof(value), NULL, 0, NULL, NULL);
    command = BC_EXIT_LOOPER;
    exchange(fd, &command, sizeof(command), NULL, 0);
    return NULL;
}

static void wait_ready(int fd, int epoll)
{
    struct epoll_event event;
    struct pollfd pollfd = {fd, POLLIN, 0};
    require(epoll_wait(epoll, &event, 1, 3000) == 1 && event.data.fd == fd
            && (event.events & EPOLLIN), "epoll readiness");
    require(poll(&pollfd, 1, 0) == 1 && (pollfd.revents & POLLIN), "poll readiness");
}

static int monitor(int fd)
{
    int epoll = epoll_create1(EPOLL_CLOEXEC);
    struct epoll_event event = {.events = EPOLLIN, .data.fd = fd};
    require(epoll >= 0 && epoll_ctl(epoll, EPOLL_CTL_ADD, fd, &event) == 0, "monitor Binder");
    return epoll;
}

struct Array_payload {
    struct binder_buffer_object parent;
    struct binder_fd_array_object array;
};

// BC_FREE_BUFFER must release the borrowed slots, but never an FD installed later.
static void send_array(int fd, uint32_t handle, int file)
{
    int fds[] = {file, file};
    struct Array_payload payload = {
        .parent = {.hdr.type = BINDER_TYPE_PTR, .buffer = (uintptr_t)fds, .length = sizeof(fds)},
        .array = {.hdr.type = BINDER_TYPE_FDA, .num_fds = 2, .parent = 0, .parent_offset = 0},
    };
    binder_size_t offsets[] = {0, sizeof(payload.parent)};
    struct __attribute__((packed)) {
        uint32_t command;
        struct binder_transaction_data_sg sg;
    } request = {BC_TRANSACTION_SG, {
        .transaction_data = {.target.handle = handle, .code = 25, .data_size = sizeof(payload),
            .offsets_size = sizeof(offsets), .data.ptr.buffer = (uintptr_t)&payload,
            .data.ptr.offsets = (uintptr_t)offsets}, .buffers_size = sizeof(fds)}};
    unsigned char out[256];
    struct binder_transaction_data reply;
    size_t n = exchange(fd, &request, sizeof(request), out, sizeof(out));
    uint32_t event;
    while (!(event = events(fd, out, n, &reply, NULL)))
        n = exchange(fd, NULL, 0, out, sizeof(out));
    require(event == BR_REPLY && reply.data_size == sizeof(int), "array reply");
    free_buffer(fd, reply);
}

static void receive_array(int fd, struct binder_transaction_data request, struct Notices *notices)
{
    struct Array_payload payload;
    int fds[2];
    require(request.data_size == sizeof(payload), "array payload");
    memcpy(&payload, (void *)(uintptr_t)request.data.ptr.buffer, sizeof(payload));
    require(payload.parent.length == sizeof(fds) && payload.array.num_fds == 2, "array length");
    memcpy(fds, (void *)(uintptr_t)payload.parent.buffer, sizeof(fds));
    require(fds[0] != fds[1] && fcntl(fds[0], F_GETFD) == FD_CLOEXEC
            && fcntl(fds[1], F_GETFD) == FD_CLOEXEC, "array descriptor flags");
    int alias = dup(fds[0]);
    require(alias >= 0 && !close(fds[0]) && dup2(alias, fds[0]) == fds[0]
            && !close(alias), "reuse borrowed number");
    free_buffer(fd, request);
    require(fcntl(fds[1], F_GETFD) == -1 && errno == EBADF, "borrowed descriptor released");
    require(fcntl(fds[0], F_GETFD) == 0 && !close(fds[0]), "replacement survived");
    int ok = 1;
    call(fd, BC_REPLY, 0, 0, 0, &ok, sizeof(ok), NULL, 0, NULL, notices);
    puts("PASS: Binder borrowed FD lifetime and reuse.");
}

static void owner(int fd)
{
    struct flat_binder_object nodes[2] = {
        {.hdr.type = BINDER_TYPE_BINDER, .flags = FLAT_BINDER_FLAG_ACCEPTS_FDS, .binder = 0x1000, .cookie = 0x1008},
        {.hdr.type = BINDER_TYPE_BINDER, .binder = 0x2000, .cookie = 0x2008},
    };
    struct Notices notices = {0};
    struct binder_transaction_data response;
    require(call(fd, BC_TRANSACTION, 0, 8, 0, nodes, sizeof(nodes), node_offsets, 2, &response, &notices)
            == BR_TRANSACTION && response.code == 10 && response.target.ptr == 0x1000,
            "callback before entering pool");
    require(response.data_size == sizeof(bulk), "large callback size");
    call(fd, BC_REPLY, 0, 0, 0, (void *)(uintptr_t)response.data.ptr.buffer, sizeof(bulk), NULL, 0, NULL, &notices);
    free_buffer(fd, response);
    unsigned char buffer[256];
    size_t n = exchange(fd, NULL, 0, buffer, sizeof(buffer));
    require(events(fd, buffer, n, &response, &notices) == BR_REPLY && response.data_size == sizeof(uint64_t)
            && *(uint64_t *)(uintptr_t)response.data.ptr.buffer == 42, "publish nodes");
    free_buffer(fd, response);
    require(notices.weak == 2 && notices.strong == 2, "owner reference notification");
    uint32_t enter = BC_ENTER_LOOPER;
    exchange(fd, &enter, sizeof(enter), NULL, 0);
    int epoll = monitor(fd);
    unsigned received = 0;
    bool first = true;
    while (received < 4 || notices.releases < 2 || notices.decrefs < 2) {
        unsigned char reply[256];
        struct binder_transaction_data request;
        wait_ready(fd, epoll);
        size_t length = exchange(fd, NULL, 0, reply, sizeof(reply));
        uint32_t event = events(fd, reply, length, &request, &notices);
        if (!event)
            continue;
        ++received;
        require(event == BR_TRANSACTION && request.sender_euid == 1000 && request.sender_pid == (request.flags & TF_ONE_WAY ? 0 : 3),
                "third Task credential");
        if (request.code == 23 || request.code == 24) {
            require((request.flags & TF_ONE_WAY) && request.code == (first ? 23 : 24), "oneway order");
            if (first) {
                pthread_t worker;
                require(notices.spawns == 1 && pthread_create(&worker, NULL, pool_worker, &fd) == 0
                        && pthread_join(worker, NULL) == 0, "pool worker");
                uint32_t limit = 0;
                require(ioctl(fd, BINDER_SET_MAX_THREADS, &limit) == 0, "stop pool expansion");
                first = false;
            }
            free_buffer(fd, request);
            continue;
        }
        if (request.code == 25) {
            receive_array(fd, request, &notices);
            continue;
        }
        if (request.code == 21) {
            require(request.target.ptr == 0x1000 && request.cookie == 0x1008
                    && request.data_size == 2 * sizeof(struct binder_fd_object), "first node route");
            struct binder_fd_object file;
            memcpy(&file, (void *)(uintptr_t)(request.data.ptr.buffer + sizeof(file)), sizeof(file));
            char magic[3];
            require(file.hdr.type == BINDER_TYPE_FD && read(file.fd, magic, 3) == 3
                    && !memcmp(magic, "\177EL", 3) && close(file.fd) == 0, "read transferred file");
            struct binder_fd_object object;
            memcpy(&object, (void *)(uintptr_t)request.data.ptr.buffer, sizeof(object));
            require(object.hdr.type == BINDER_TYPE_FD && (fcntl(object.fd, F_GETFD) & FD_CLOEXEC),
                    "received descriptor");
            uint64_t *shared = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, object.fd, 0);
            require(shared != MAP_FAILED && *shared == 41, "received shared memory");
            // mmapだけでは、受信側で書き込み可能なfdとして復元されたか分からない。
            require(write(object.fd, "X", 1) == 1 && *(char *)shared == 'X', "write received memfd");
            *shared = 42;
            require(munmap(shared, 4096) == 0, "unmap received descriptor");
            free_buffer(fd, request);
            uint32_t limit = 1;
            require(ioctl(fd, BINDER_SET_MAX_THREADS, &limit) == 0, "pool limit");
            call(fd, BC_REPLY, 0, 0, 0, &object, sizeof(object), node_offsets, 1, NULL, &notices);
            require(close(object.fd) == 0, "close received descriptor");
            continue;
        }
        require(0, "unexpected node request");
    }
    require(close(epoll) == 0 && !first, "pool completed");
    puts("PASS: Binder nested RPC, thread pool and ordered oneway.");
    require(received == 4 && notices.releases == 2 && notices.decrefs == 2, "last reference release");
    puts("PASS: Binder node identity and owner reference release.");
    puts("PASS: Binder request and reply.");
}

static void death(int fd, uint32_t command, uint32_t handle)
{
    struct __attribute__((packed)) {
        uint32_t command;
        struct binder_handle_cookie watch;
    } request = {command, {handle, 0x12345678}};
    exchange(fd, &request, sizeof(request), NULL, 0);
}

static void check_death(int fd)
{
    int epoll = monitor(fd);
    wait_ready(fd, epoll);
    struct Free_command event;
    require(exchange(fd, NULL, 0, (void *)&event, sizeof(event)) == sizeof(event)
            && event.command == BR_DEAD_BINDER && event.address == 0x12345678, "manager death");
    death(fd, BC_CLEAR_DEATH_NOTIFICATION, 0);
    event.command = BC_DEAD_BINDER_DONE;
    require(exchange(fd, &event, sizeof(event), (void *)&event, sizeof(event)) == sizeof(event)
            && event.command == BR_CLEAR_DEATH_NOTIFICATION_DONE && event.address == 0x12345678,
            "clear death notification");
    struct pollfd pollfd = {fd, POLLIN, 0};
    require(poll(&pollfd, 1, 0) == 0 && close(epoll) == 0, "death notification once");
    puts("PASS: Binder death notification and polling.");
}

static void recipient(int fd)
{
    struct flat_binder_object nodes[2];
    death(fd, BC_REQUEST_DEATH_NOTIFICATION, 0);
    for (unsigned pass = 0; pass < 2; ++pass) {
        struct binder_transaction_data response;
        for (;;) {
            require(call(fd, BC_TRANSACTION, 0, 9, 0, NULL, 0, NULL, 0, &response, NULL)
                    == BR_REPLY, "lookup reply");
            if (!(response.flags & TF_STATUS_CODE))
                break;
            require(response.data_size == sizeof(int32_t)
                    && *(int32_t *)(uintptr_t)response.data.ptr.buffer == -EAGAIN, "lookup retry");
            free_buffer(fd, response);
            usleep(10000);
        }
        struct flat_binder_object received[2];
        get_objects(response, received);
        require(received[0].hdr.type == (pass ? BINDER_TYPE_WEAK_HANDLE : BINDER_TYPE_HANDLE)
                && received[1].hdr.type == BINDER_TYPE_HANDLE, "transferred reference types");
        for (unsigned i = 0; i < 2; ++i)
            if (pass)
                require(received[i].handle == nodes[i].handle, "canonical handle");
            else {
                nodes[i] = received[i];
                ref(fd, BC_ACQUIRE, nodes[i].handle);
                ref(fd, BC_INCREFS, nodes[i].handle);
            }
        free_buffer(fd, response);
    }
    check_death(fd);
    death(fd, BC_REQUEST_DEATH_NOTIFICATION, nodes[0].handle);
    death(fd, BC_CLEAR_DEATH_NOTIFICATION, nodes[0].handle);
    struct Free_command cleared;
    require(exchange(fd, NULL, 0, (void *)&cleared, sizeof(cleared)) == sizeof(cleared)
            && cleared.command == BR_CLEAR_DEATH_NOTIFICATION_DONE, "cancel live watch");
    int memory = syscall(SYS_memfd_create, "binder", MFD_CLOEXEC);
    require(memory >= 0 && ftruncate(memory, 4096) == 0, "create shared memory");
    uint64_t *shared = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, memory, 0);
    require(shared != MAP_FAILED, "map shared memory");
    *shared = 41;
    struct binder_fd_object object = {.hdr.type = BINDER_TYPE_FD, .fd = memory};
    int library = open("/fixture", O_RDONLY);
    require(library >= 0, "open ELF fixture");
    send_array(fd, nodes[0].handle, library);
    struct binder_fd_object pair[] = {object, {.hdr.type = BINDER_TYPE_FD, .fd = library}};
    struct binder_transaction_data response;
    require(call(fd, BC_TRANSACTION, nodes[1].handle, 21, 0, &object, sizeof(object),
                 node_offsets, 1, &response, NULL) == BR_FAILED_REPLY, "node rejects descriptors");
    require(call(fd, BC_TRANSACTION, nodes[0].handle, 21, TF_ACCEPT_FDS, pair, sizeof(pair),
                 node_offsets, 2, &response, NULL) == BR_REPLY
            && response.data_size == sizeof(object), "direct first node");
    char last;
    require(read(library, &last, 1) == 1 && last == 'F' && close(library) == 0, "shared file position");
    memcpy(&object, (void *)(uintptr_t)response.data.ptr.buffer, sizeof(object));
    require(object.hdr.type == BINDER_TYPE_FD && (fcntl(object.fd, F_GETFD) & FD_CLOEXEC),
            "descriptor in reply");
    uint64_t *returned = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, object.fd, 0);
    require(returned != MAP_FAILED && *returned == 42 && munmap(returned, 4096) == 0
            && close(object.fd) == 0, "shared memory in reply");
    free_buffer(fd, response);
    require(*shared == 42 && munmap(shared, 4096) == 0 && close(memory) == 0, "shared memory transfer");
    puts("PASS: Binder fd and shared memory transfer.");
    require(call(fd, BC_TRANSACTION, nodes[0].handle, 23, TF_ONE_WAY, NULL, 0, NULL, 0,
                 NULL, NULL) == 0, "oneway completion");
    require(call(fd, BC_TRANSACTION, nodes[0].handle, 24, TF_ONE_WAY, NULL, 0, NULL, 0,
                 NULL, NULL) == 0, "queued oneway completion");
    require(call(fd, BC_TRANSACTION, nodes[1].handle, 22, 0, &nodes[0], sizeof(nodes[0]), node_offsets, 1,
                 &response, NULL) == BR_REPLY && *(uint64_t *)(uintptr_t)response.data.ptr.buffer == 42,
            "direct second node and returned reference");
    free_buffer(fd, response);
    for (unsigned i = 0; i < 2; ++i) {
        ref(fd, BC_RELEASE, nodes[i].handle);
        require(call(fd, BC_TRANSACTION, nodes[i].handle, 21, 0, NULL, 0, NULL, 0, &response, NULL)
                == BR_FAILED_REPLY, "weak reference cannot transact");
        ref(fd, BC_DECREFS, nodes[i].handle);
    }
    puts("PASS: Binder nodes transferred to third Task.");
    puts("PASS: Binder request and reply.");
}

int main(int argc, char **argv)
{
    require(argc == 2, "role");
    int fd = open("/dev/binder", O_RDWR | O_CLOEXEC);
    if (!strcmp(argv[1], "fork")) {
        struct stat st;
        require(fd >= 0 && fstat(fd, &st) == 0 && S_ISCHR(st.st_mode), "character device");
        pid_t child = fork();
        require(child >= 0, "fork with device");
        if (!child) {
            // 子はモジュールを再ロードする。親の受付gateも資格情報も継承しない。
            int other = open("/dev/binder", O_RDWR | O_CLOEXEC);
            _exit(other == -1 && errno == EACCES ? 0 : 1);
        }
        int status;
        require(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status),
                "module restored in child");
        struct binder_version version;
        require(!ioctl(fd, BINDER_VERSION, &version) && !close(fd), "parent device after fork");
        puts("PASS: Binder module restored on fork.");
        return 0;
    }
    if (!strcmp(argv[1], "denied")) {
        require(fd < 0 && errno == EACCES, "missing credential");
        puts("PASS: Binder credential absent.");
        return 0;
    }
    struct binder_version version;
    uint32_t max_threads = 0;
    require(fd >= 0 && ioctl(fd, BINDER_VERSION, &version) == 0
            && version.protocol_version == BINDER_CURRENT_PROTOCOL_VERSION
            && ioctl(fd, BINDER_SET_MAX_THREADS, &max_threads) == 0, "initialize");
    void *buffer = mmap(NULL, 128 * 1024, PROT_READ, MAP_PRIVATE, fd, 0);
    require(buffer != MAP_FAILED, "receive buffer");
    if (!strcmp(argv[1], "manager"))
        manager(fd);
    else if (!strcmp(argv[1], "delegated"))
        recipient(fd);
    else
        owner(fd);
    require(munmap(buffer, 128 * 1024) == 0 && close(fd) == 0, "close");
    return 0;
}
