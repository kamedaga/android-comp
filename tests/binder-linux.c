#define _GNU_SOURCE
#include <sys/socket.h>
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

enum { Registration_count = 160 };
static void get_objects(struct binder_transaction_data data, struct flat_binder_object objects[2], unsigned count)
{
    require(data.data_size == count * sizeof(*objects) && data.offsets_size == count * sizeof(binder_size_t),
            "object array lengths");
    const binder_size_t *offsets = (const void *)(uintptr_t)data.data.ptr.offsets;
    const struct flat_binder_object *received = (const void *)(uintptr_t)data.data.ptr.buffer;
    for (unsigned i = 0; i < count; ++i) {
        require(offsets[i] == i * sizeof(*objects), "object offsets");
        if (i < 2) objects[i] = received[i];
        else require(received[i].hdr.type == BINDER_TYPE_HANDLE && received[i].handle == objects[i % 2].handle,
                     "same handle after split IPC");
    }
}

static const binder_size_t node_offsets[2] = {0, sizeof(struct flat_binder_object)};

enum { Callback_rounds = 6 };

static void manager(int fd)
{
    struct flat_binder_object context = {.hdr.type = BINDER_TYPE_BINDER};
    require(ioctl(fd, BINDER_SET_CONTEXT_MGR_EXT, &context) == 0, "context manager");
    uint32_t enter = BC_ENTER_LOOPER;
    exchange(fd, &enter, sizeof(enter), NULL, 0);
    struct flat_binder_object nodes[2];
    bool registered = false;
    unsigned fetched = 0, callbacks = 0;
    for (;;) {
        unsigned char reply[256];
        size_t bytes = exchange(fd, NULL, 0, reply, sizeof(reply));
        struct binder_transaction_data request;
        require(events(fd, reply, bytes, &request, NULL) == BR_TRANSACTION
                && request.sender_euid == 1000 && request.sender_pid == 101
                && request.target.ptr == 0, "manager credential and request");
        if (request.code == 11) {
            free_buffer(fd, request);
            uint64_t value = 123;
            call(fd, BC_REPLY, 0, 0, 0, &value, sizeof(value), NULL, 0, NULL, NULL);
        } else if (request.code == 12) {
            require(fetched == 2, "finish after lookup");
            free_buffer(fd, request);
            break; // 返信gateを保持したまま終了する。
        } else if (request.code == 13) {
            // 同一オブジェクトの再送で通常経路と高速経路の両方を通す。
            struct flat_binder_object obj;
            require(registered && request.data_size == sizeof(obj), "registered callback");
            memcpy(&obj, (void *)(uintptr_t)request.data.ptr.buffer, sizeof(obj));
            require(obj.hdr.type == BINDER_TYPE_HANDLE && obj.handle == nodes[0].handle
                    && obj.flags == (FLAT_BINDER_FLAG_ACCEPTS_FDS | 12) && !obj.cookie, "callback metadata");
            free_buffer(fd, request);
            struct binder_transaction_data nested;
            ++callbacks;
            require(call(fd, BC_TRANSACTION, obj.handle, 14, 0, &callbacks, sizeof(callbacks),
                         NULL, 0, &nested, NULL) == BR_REPLY && nested.data_size == sizeof(callbacks)
                    && *(unsigned *)(uintptr_t)nested.data.ptr.buffer == callbacks, "nested reply");
            free_buffer(fd, nested);
            call(fd, BC_REPLY, 0, 0, 0, &callbacks, sizeof(callbacks), NULL, 0, NULL, NULL);
        } else if (request.code == 8) {
            require(!registered, "register once");
            get_objects(request, nodes, Registration_count);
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
            if (callbacks < Callback_rounds) {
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

enum { Array_fds = 32 };

// Binder で受け取った端点から SCM_RIGHTS で別の FD を返す。
static void stream_rights(int socket_fd, bool send, int *files, size_t count)
{
    char byte = send ? 'c' : 0;
    struct iovec v = {&byte, 1};
    union { struct cmsghdr alignment; char bytes[CMSG_SPACE(Array_fds * sizeof(int))]; } control = {0};
    size_t size = count * sizeof(int);
    require(CMSG_SPACE(size) <= sizeof(control.bytes), "control buffer size");
    struct msghdr msg = {.msg_iov = &v, .msg_iovlen = 1,
                         .msg_control = control.bytes, .msg_controllen = CMSG_SPACE(size)};
    struct cmsghdr *h = CMSG_FIRSTHDR(&msg);
    if (send) {
        h->cmsg_level = SOL_SOCKET;
        h->cmsg_type = SCM_RIGHTS;
        h->cmsg_len = CMSG_LEN(size);
        memcpy(CMSG_DATA(h), files, size);
        require(sendmsg(socket_fd, &msg, 0) == 1, "pass descriptors through delegated stream");
        return;
    }
    require(recvmsg(socket_fd, &msg, MSG_CMSG_CLOEXEC) == 1 && byte == 'c'
            && !(msg.msg_flags & MSG_CTRUNC) && CMSG_FIRSTHDR(&msg) && h->cmsg_level == SOL_SOCKET
            && h->cmsg_type == SCM_RIGHTS && h->cmsg_len == CMSG_LEN(size), "receive delegated stream rights");
    memcpy(files, CMSG_DATA(h), size);
    for (size_t i = 0; i < count; ++i)
        require(fcntl(files[i], F_GETFD) == FD_CLOEXEC, "received file flags");
}


struct Array_payload {
    struct binder_buffer_object parent;
    struct binder_fd_array_object array;
};

// BC_FREE_BUFFER must release the borrowed slots, but never an FD installed later.
static void send_array(int fd, uint32_t handle, int file)
{
    int sockets[2], fds[Array_fds];
    require(!socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, sockets), "stream pair");
    require(write(sockets[0], "ab", 2) == 2, "queue stream bytes");
    for (unsigned i = 0; i < Array_fds; ++i)
        fds[i] = i < 2 ? sockets[1] : file;
    struct Array_payload payload = {
        .parent = {.hdr.type = BINDER_TYPE_PTR, .buffer = (uintptr_t)fds, .length = sizeof(fds)},
        .array = {.hdr.type = BINDER_TYPE_FDA, .num_fds = Array_fds, .parent = 0, .parent_offset = 0},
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
    int received, nested[3];
    stream_rights(sockets[0], false, &received, 1);
    require(!close(received), "close transferred file");
    int many[Array_fds];
    stream_rights(sockets[0], false, many, Array_fds);
    for (unsigned i = 0; i < Array_fds; ++i)
        require(!close(many[i]), "close long SCM_RIGHTS batch");
    stream_rights(sockets[0], false, nested, 3);
    char byte;
    require(pread(nested[0], &byte, 1, 0) == 1 && byte == 'a', "first memfd");
    require(pread(nested[2], &byte, 1, 0) == 1 && byte == 'b', "second memfd");
    stream_rights(nested[1], true, &file, 1);
    for (unsigned i = 0; i < 3; ++i)
        require(!close(nested[i]), "close received descriptor");
    int ends[2][2];
    for (unsigned side = 0; side < 2; ++side)
        stream_rights(sockets[0], false, ends[side], 2);
    for (unsigned i = 0; i < 2; ++i) {
        stream_rights(ends[0][i], true, &file, 1);
        stream_rights(ends[1][i], false, &received, 1);
        require(!close(received) && !close(ends[0][i]) && !close(ends[1][i]), "close reunited endpoints");
    }
    close(sockets[0]);
    close(sockets[1]);
    free_buffer(fd, reply);
}

static void receive_array(int fd, struct binder_transaction_data request, struct Notices *notices)
{
    struct Array_payload payload;
    int fds[Array_fds];
    require(request.data_size == sizeof(payload), "array payload");
    memcpy(&payload, (void *)(uintptr_t)request.data.ptr.buffer, sizeof(payload));
    require(payload.parent.length == sizeof(fds) && payload.array.num_fds == Array_fds, "array length");
    memcpy(fds, (void *)(uintptr_t)payload.parent.buffer, sizeof(fds));
    require(fds[0] != fds[1] && fcntl(fds[0], F_GETFD) == FD_CLOEXEC
            && fcntl(fds[1], F_GETFD) == FD_CLOEXEC, "array descriptor flags");
    char byte;
    require(read(fds[0], &byte, 1) == 1 && byte == 'a'
            && read(fds[1], &byte, 1) == 1 && byte == 'b', "stream aliases preserve unread bytes");
    stream_rights(fds[0], true, &fds[2], 1);
    int many[Array_fds];
    for (unsigned i = 0; i < Array_fds; ++i)
        many[i] = fds[2];
    stream_rights(fds[0], true, many, Array_fds);
    int nested[2];
    require(!socketpair(AF_UNIX, SOCK_STREAM, 0, nested), "nested stream pair");
    // WebView の合成処理と同じ組合せ。38 個の cap は 1 回の IPC に収まらない。
    int batch[] = {syscall(SYS_memfd_create, "first", MFD_CLOEXEC), nested[1],
                   syscall(SYS_memfd_create, "second", MFD_CLOEXEC)};
    require(write(batch[0], "a", 1) == 1 && write(batch[2], "b", 1) == 1, "initialize memfds");
    stream_rights(fds[0], true, batch, 3);
    for (unsigned i = 0; i < 3; ++i)
        require(!close(batch[i]), "close sent descriptor");
    // 独立した 2 組の socketpair を、片端ずつ別々のメッセージで渡す。
    int first[2], second[2];
    require(!socketpair(AF_UNIX, SOCK_STREAM, 0, first)
            && !socketpair(AF_UNIX, SOCK_STREAM, 0, second), "create split pairs");
    for (unsigned side = 0; side < 2; ++side) {
        int ends[] = {first[side], second[side]};
        stream_rights(fds[0], true, ends, 2);
        require(!close(ends[0]) && !close(ends[1]), "close original endpoints");
    }
    int alias = dup(fds[0]);
    require(alias >= 0 && !close(fds[0]) && dup2(alias, fds[0]) == fds[0]
            && !close(alias), "reuse borrowed number");
    free_buffer(fd, request);
    for (unsigned i = 1; i < Array_fds; ++i)
        require(fcntl(fds[i], F_GETFD) == -1 && errno == EBADF, "borrowed descriptor released");
    require(fcntl(fds[0], F_GETFD) == 0 && !close(fds[0]), "replacement survived");
    int ok = 1;
    call(fd, BC_REPLY, 0, 0, 0, &ok, sizeof(ok), NULL, 0, NULL, notices);
    int returned;
    stream_rights(nested[0], false, &returned, 1);
    require(!close(returned) && !close(nested[0]), "receive FD over nested stream");
    puts("PASS: Binder stream multi-part SCM_RIGHTS.");
    puts("PASS: Binder borrowed FD lifetime and reuse.");
}

// 受信側で本文を変えて返す。元の要求をそのまま読み直しても合格しない。
static void payload_reply(int fd, struct binder_transaction_data request, struct Notices *notices)
{
    const unsigned char *p = (const void *)(uintptr_t)request.data.ptr.buffer;
    size_t n = request.data_size;
    require(n && n <= sizeof(bulk), "transfer length");
    for (size_t i = 0; i < n; ++i)
        bulk[i] = p[i] ^ 0xa5;
    if (request.code == 27) {
        require(n == 1024, "short request");
        memset(bulk + n, 0x3c, sizeof(bulk) - n);
        n = sizeof(bulk);
    }
    // 64 KiBの次に64 KiB+3の要求が来る。返信前に128 KiBの受信枠を返す。
    free_buffer(fd, request);
    call(fd, BC_REPLY, 0, 0, 0, bulk, n, NULL, 0, NULL, notices);
}

// 受信スレッドを共有メモリで止め、経路切替とリング拡張を未読の状態で起こす。
enum { Switch_at = 300, Grow_at = Switch_at + 1 + 1100 };

static size_t burst_size(unsigned i)
{
    if (i == Switch_at + 1) return 257;
    if (i == Grow_at) return 4097;
    return sizeof(uint32_t);
}

static void send_burst(int fd, uint32_t handle, uint64_t *ready)
{
    for (uint32_t i = 0; i <= Grow_at; ++i) {
        memcpy(bulk, &i, sizeof(i));
        unsigned flags = TF_ONE_WAY | (i == Switch_at ? TF_CLEAR_BUF : 0);
        require(!call(fd, BC_TRANSACTION, handle, 28, flags, bulk, burst_size(i),
                      NULL, 0, NULL, NULL), "enqueue oneway burst");
    }
    __atomic_store_n(ready, 1, __ATOMIC_RELEASE);
}

static void receive_burst(int fd, uint64_t *ready, struct Notices *notices)
{
    while (!__atomic_load_n(ready, __ATOMIC_ACQUIRE))
        usleep(1000);
    for (uint32_t i = 0; i <= Grow_at; ++i) {
        unsigned char reply[256];
        struct binder_transaction_data t;
        size_t n = exchange(fd, NULL, 0, reply, sizeof(reply));
        require(events(fd, reply, n, &t, notices) == BR_TRANSACTION && t.code == 28
                && (t.flags & TF_ONE_WAY) && t.data_size == burst_size(i)
                && *(uint32_t *)(uintptr_t)t.data.ptr.buffer == i, "oneway burst order");
        free_buffer(fd, t);
    }
    puts("PASS: Binder oneway fallback and ring growth.");
}

// 基本8枠と追加128枠を超える個数を循環し、close後に同じ番号を別のmemfdで再利用する。
static void check_rotating_fds(int fd, uint32_t handle)
{
    enum { Count = 8 + 128 + 1 };
    int files[Count];
    for (unsigned pass = 0; pass < 2; ++pass) {
        for (unsigned i = 0; i < Count; ++i) {
            unsigned value = pass * Count + i;
            files[i] = syscall(SYS_memfd_create, "cycle", MFD_CLOEXEC);
            require(files[i] >= 0 && !ftruncate(files[i], 4096)
                    && write(files[i], &value, sizeof(value)) == sizeof(value), "prepare rotating FD");
        }
        for (unsigned i = 0; i < 2 * Count; ++i) {
            struct binder_fd_object obj = {.hdr.type = BINDER_TYPE_FD, .fd = files[i % Count]};
            struct binder_transaction_data reply;
            require(call(fd, BC_TRANSACTION, handle, 30, 0, &obj, sizeof(obj), node_offsets, 1,
                         &reply, NULL) == BR_REPLY && reply.data_size == sizeof(unsigned)
                    && *(unsigned *)(uintptr_t)reply.data.ptr.buffer == pass * Count + i % Count,
                    "rotating FD identity");
            free_buffer(fd, reply);
        }
        for (unsigned i = 0; i < Count; ++i)
            require(!close(files[i]), "close rotating FD");
    }
    puts("PASS: Binder rotating FD identity and reuse.");
}

static void owner(int fd)
{
    require(syscall(SYS_setpriority, 0, 0, 7) == 0, "set worker nice");
    struct flat_binder_object nodes[2] = {
        {.hdr.type = BINDER_TYPE_BINDER, .flags = (FLAT_BINDER_FLAG_ACCEPTS_FDS | 12), .binder = 0x1000, .cookie = 0x1008},
        {.hdr.type = BINDER_TYPE_BINDER, .binder = 0x2000, .cookie = 0x2008},
    };
    struct Notices notices = {0};
    struct binder_transaction_data response;
    // Cross the old 128-object limit and exercise multiple capability batches.
    struct flat_binder_object registration[Registration_count];
    binder_size_t offsets[Registration_count];
    for (unsigned i = 0; i < Registration_count; ++i) {
        registration[i] = nodes[i % 2];
        offsets[i] = i * sizeof(registration[0]);
    }
    require(call(fd, BC_TRANSACTION, 0, 8, 0, registration, sizeof(registration),
                 offsets, Registration_count, &response, &notices)
            == BR_TRANSACTION && response.code == 10 && response.target.ptr == 0x1000,
            "callback before entering pool");
    require(syscall(SYS_getpriority, 0, 0) == 20, "nested priority inheritance");
    require(response.data_size == sizeof(bulk), "large callback size");
    call(fd, BC_REPLY, 0, 0, 0, (void *)(uintptr_t)response.data.ptr.buffer, sizeof(bulk), NULL, 0, NULL, &notices);
    free_buffer(fd, response);
    unsigned char buffer[256];
    size_t n = exchange(fd, NULL, 0, buffer, sizeof(buffer));
    require(events(fd, buffer, n, &response, &notices) == BR_REPLY && response.data_size == sizeof(uint64_t)
            && *(uint64_t *)(uintptr_t)response.data.ptr.buffer == 42, "publish nodes");
    free_buffer(fd, response);
    require(syscall(SYS_getpriority, 0, 0) == 13, "restore worker nice");
    puts("PASS: Binder priority inheritance and restoration.");
    require(notices.weak == 2 && notices.strong == 2, "owner reference notification");
    for (unsigned i = 1; i <= Callback_rounds; ++i) {
        unsigned flags = i % 2 ? TF_CLEAR_BUF : 0;
        require(call(fd, BC_TRANSACTION, 0, 13, flags, nodes, sizeof(nodes[0]), node_offsets, 1,
                     &response, &notices) == BR_TRANSACTION && response.code == 14
                && response.target.ptr == nodes[0].binder && response.data_size == sizeof(i)
                && *(unsigned *)(uintptr_t)response.data.ptr.buffer == i, "nested registered callback");
        free_buffer(fd, response);
        uint32_t event = call(fd, BC_REPLY, 0, 0, 0, &i, sizeof(i), NULL, 0, &response, &notices);
        while (!event) {
            n = exchange(fd, NULL, 0, buffer, sizeof(buffer));
            event = events(fd, buffer, n, &response, &notices);
        }
        require(event == BR_REPLY && response.data_size == sizeof(i)
                && *(unsigned *)(uintptr_t)response.data.ptr.buffer == i, "outer reply after callback");
        free_buffer(fd, response);
    }
    puts("PASS: Binder registered callback flags and nested RPC.");
    uint32_t enter = BC_ENTER_LOOPER;
    exchange(fd, &enter, sizeof(enter), NULL, 0);
    int epoll = monitor(fd);
    unsigned received = 0;
    bool first = true;
    uint64_t *shared = NULL;
    while (received < 5 || notices.releases < 2 || notices.decrefs < 2) {
        unsigned char reply[256];
        struct binder_transaction_data request;
        wait_ready(fd, epoll);
        size_t length = exchange(fd, NULL, 0, reply, sizeof(reply));
        uint32_t event = events(fd, reply, length, &request, &notices);
        if (!event)
            continue;
        require(event == BR_TRANSACTION && request.sender_euid == 1000 && request.sender_pid == (request.flags & TF_ONE_WAY ? 0 : 3),
                "third Task credential");
        require(syscall(SYS_getpriority, 0, 0) == (request.flags & TF_ONE_WAY ? 13 : 20),
                "sync-only worker priority");
        if (request.code == 30) {
            struct binder_fd_object file;
            unsigned value;
            require(request.data_size == sizeof(file), "rotating FD payload");
            memcpy(&file, (void *)(uintptr_t)request.data.ptr.buffer, sizeof(file));
            require(file.hdr.type == BINDER_TYPE_FD && fcntl(file.fd, F_GETFD) == FD_CLOEXEC
                    && pread(file.fd, &value, sizeof(value), 0) == sizeof(value)
                    && close(file.fd) == 0, "read rotating FD");
            free_buffer(fd, request);
            call(fd, BC_REPLY, 0, 0, 0, &value, sizeof(value), NULL, 0, NULL, &notices);
            continue;
        }
        if (request.code == 26 || request.code == 27) {
            payload_reply(fd, request, &notices);
            continue;
        }
        ++received;
        if (request.code == 29) {
            require(received == 5 && request.target.ptr == 0x1000 && (request.flags & TF_ONE_WAY)
                    && notices.releases < 2, "oneway survives last handle release");
            free_buffer(fd, request);
            puts("PASS: Binder oneway after last handle release.");
            continue;
        }
        if (request.code == 23 || request.code == 24) {
            require(request.data_size == 1024, "oneway size");
            const unsigned char *p = (const void *)(uintptr_t)request.data.ptr.buffer;
            for (size_t i = 0; i < 1024; ++i)
                require(p[i] == request.code, "oneway snapshot");
            require((request.flags & TF_ONE_WAY) && request.code == (first ? 23 : 24), "oneway order");
            if (first) {
                pthread_t worker;
                require(notices.spawns == 1 && pthread_create(&worker, NULL, pool_worker, &fd) == 0
                        && pthread_join(worker, NULL) == 0, "pool worker");
                uint32_t limit = 0;
                require(ioctl(fd, BINDER_SET_MAX_THREADS, &limit) == 0, "stop pool expansion");
                // 最後のonewayを取り出す前に送信元が全参照を解放するのを待つ。
                while (__atomic_load_n(shared + 1, __ATOMIC_ACQUIRE) != 2)
                    usleep(1000);
                __atomic_store_n(shared + 1, 3, __ATOMIC_RELEASE);
                require(munmap(shared, 4096) == 0, "unmap received descriptor");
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
            shared = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, object.fd, 0);
            require(shared != MAP_FAILED && *shared == 41, "received shared memory");
            // mmapだけでは、受信側で書き込み可能なfdとして復元されたか分からない。
            require(write(object.fd, "X", 1) == 1 && *(char *)shared == 'X', "write received memfd");
            *shared = 42;
            free_buffer(fd, request);
            call(fd, BC_REPLY, 0, 0, 0, &object, sizeof(object), node_offsets, 1, NULL, &notices);
            receive_burst(fd, shared + 1, &notices);
            uint32_t limit = 1;
            require(ioctl(fd, BINDER_SET_MAX_THREADS, &limit) == 0, "pool limit");
            require(close(object.fd) == 0, "close received descriptor");
            continue;
        }
        require(0, "unexpected node request");
    }
    require(close(epoll) == 0 && !first, "pool completed");
    puts("PASS: Binder nested RPC, thread pool and ordered oneway.");
    require(received == 5 && notices.releases == 2 && notices.decrefs == 2, "last reference release");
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

struct Overlap {
    int fd;
    uint32_t handle;
};

static void *second_call(void *arg)
{
    struct Overlap *other = arg;
    unsigned char data[8193];
    memset(data, 0x55, sizeof(data));
    struct binder_transaction_data response;
    require(call(other->fd, BC_TRANSACTION, other->handle, 26, 0, data, sizeof(data), NULL, 0,
                 &response, NULL) == BR_REPLY && response.data_size == sizeof(data), "second thread reply");
    const unsigned char *p = (const void *)(uintptr_t)response.data.ptr.buffer;
    for (size_t i = 0; i < sizeof(data); ++i)
        require(p[i] == (0x55 ^ 0xa5), "second thread data");
    free_buffer(other->fd, response);
    return NULL;
}

static void check_overlap(int fd, uint32_t handle)
{
    // 最初のcallをreadせずに保持し、別threadから同じnodeへ送る。
    memset(bulk, 0xcc, 1024);
    struct Transaction_command first = {BC_TRANSACTION, {
        .target.handle = handle, .code = 26, .data_size = 1024, .data.ptr.buffer = (uintptr_t)bulk}};
    exchange(fd, &first, sizeof(first), NULL, 0);
    struct Overlap other = {fd, handle};
    pthread_t tid;
    require(!pthread_create(&tid, NULL, second_call, &other) && !pthread_join(tid, NULL), "overlap thread");
    unsigned char reply[256];
    struct binder_transaction_data response;
    size_t n = exchange(fd, NULL, 0, reply, sizeof(reply));
    require(events(fd, reply, n, &response, NULL) == BR_REPLY && response.data_size == 1024, "first reply");
    const unsigned char *p = (const void *)(uintptr_t)response.data.ptr.buffer;
    for (size_t i = 0; i < 1024; ++i)
        require(p[i] == (0xcc ^ 0xa5), "first thread data");
    free_buffer(fd, response);
    puts("PASS: Binder overlapping transfers.");
}

static void check_payloads(int fd, const struct flat_binder_object *nodes)
{
    static const size_t sizes[] = {433, 1024, 4095, 4096, 4097, 65536, 65539, 1024, 1024, 1024};
    struct binder_transaction_data saved = {0};
    for (size_t k = 0; k < sizeof(sizes) / sizeof(*sizes); ++k) {
        size_t n = sizes[k];
        for (size_t i = 0; i < n; ++i)
            bulk[i] = (unsigned char)(31 * i + k);
        struct binder_transaction_data answer;
        unsigned code = k == 1 ? 27 : 26;
        uint32_t flags = k == 9 ? TF_CLEAR_BUF : 0;
        uint32_t event = call(fd, BC_TRANSACTION, nodes[k == 7].handle, code, flags,
                              bulk, n, NULL, 0, &answer, NULL);
        if (event != BR_REPLY || answer.data_size != (code == 27 ? sizeof(bulk) : n)) {
            fprintf(stderr, "transfer error k=%zu size=%zu event=%x\n", k, n, event);
            require(0, "transfer reply");
        }
        const unsigned char *p = (const void *)(uintptr_t)answer.data.ptr.buffer;
        for (size_t i = 0; i < answer.data_size; ++i)
            require(p[i] == (i < n ? (bulk[i] ^ 0xa5) : 0x3c), "transfer contents");
        if (!k)
            saved = answer;
        else
            free_buffer(fd, answer);
    }
    const unsigned char *p = (const void *)(uintptr_t)saved.data.ptr.buffer;
    for (size_t i = 0; i < saved.data_size; ++i)
        require(p[i] == ((unsigned char)(31 * i) ^ 0xa5), "earlier reply still intact");
    free_buffer(fd, saved);
    puts("PASS: Binder transfer reuse and fallback.");
}

static void recipient(int fd)
{
    struct flat_binder_object nodes[2];
    death(fd, BC_REQUEST_DEATH_NOTIFICATION, 0);
    // 送信と受信を別ioctlに分け、呼出元がopen waitに入らない場合を強制する。
    struct Transaction_command split = {BC_TRANSACTION, {.code = 11}};
    exchange(fd, &split, sizeof(split), NULL, 0);
    struct pollfd ready = {fd, POLLIN, 0};
    require(poll(&ready, 1, 3000) == 1 && (ready.revents & POLLIN), "early reply ready");
    unsigned char reply[256];
    size_t bytes = exchange(fd, NULL, 0, reply, sizeof(reply));
    struct binder_transaction_data early;
    require(events(fd, reply, bytes, &early, NULL) == BR_REPLY
            && early.data_size == sizeof(uint64_t)
            && *(uint64_t *)(uintptr_t)early.data.ptr.buffer == 123, "early reply");
    free_buffer(fd, early);
    puts("PASS: Binder reply before read.");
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
        get_objects(response, received, 2);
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
    // 連続する正常返信の直後にも、未返信のRPCで相手の死亡を検出する。
    for (unsigned i = 0; i < 32; ++i) {
        struct binder_transaction_data response;
        require(call(fd, BC_TRANSACTION, 0, 11, 0, NULL, 0, NULL, 0, &response, NULL)
                == BR_REPLY && response.data_size == sizeof(uint64_t)
                && *(uint64_t *)(uintptr_t)response.data.ptr.buffer == 123, "reply before death");
        free_buffer(fd, response);
    }
    require(call(fd, BC_TRANSACTION, 0, 12, 0, NULL, 0, NULL, 0, NULL, NULL)
            == BR_DEAD_REPLY, "manager exit during RPC");
    puts("PASS: Binder death during RPC.");
    check_death(fd);
    death(fd, BC_REQUEST_DEATH_NOTIFICATION, nodes[0].handle);
    death(fd, BC_CLEAR_DEATH_NOTIFICATION, nodes[0].handle);
    struct Free_command cleared;
    require(exchange(fd, NULL, 0, (void *)&cleared, sizeof(cleared)) == sizeof(cleared)
            && cleared.command == BR_CLEAR_DEATH_NOTIFICATION_DONE, "cancel live watch");
    check_payloads(fd, nodes);
    check_overlap(fd, nodes[0].handle);
    check_rotating_fds(fd, nodes[0].handle);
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
    send_burst(fd, nodes[0].handle, shared + 1);
    memset(bulk, 23, 1024);
    require(call(fd, BC_TRANSACTION, nodes[0].handle, 23, TF_ONE_WAY, bulk, 1024, NULL, 0,
                 NULL, NULL) == 0, "oneway completion");
    memset(bulk, 24, 1024);
    require(call(fd, BC_TRANSACTION, nodes[0].handle, 24, TF_ONE_WAY, bulk, 1024, NULL, 0,
                 NULL, NULL) == 0, "queued oneway completion");
    require(call(fd, BC_TRANSACTION, nodes[1].handle, 22, 0, &nodes[0], sizeof(nodes[0]), node_offsets, 1,
                 &response, NULL) == BR_REPLY && *(uint64_t *)(uintptr_t)response.data.ptr.buffer == 42,
            "direct second node and returned reference");
    free_buffer(fd, response);
    require(!call(fd, BC_TRANSACTION, nodes[0].handle, 29, TF_ONE_WAY, bulk, 4,
                  NULL, 0, NULL, NULL), "last oneway");
    for (unsigned i = 0; i < 2; ++i) {
        ref(fd, BC_RELEASE, nodes[i].handle);
        require(call(fd, BC_TRANSACTION, nodes[i].handle, 21, 0, NULL, 0, NULL, 0, &response, NULL)
                == BR_FAILED_REPLY, "weak reference cannot transact");
        ref(fd, BC_DECREFS, nodes[i].handle);
    }
    __atomic_store_n(shared + 1, 2, __ATOMIC_RELEASE);
    while (__atomic_load_n(shared + 1, __ATOMIC_ACQUIRE) != 3)
        usleep(1000);
    require(*shared == 42 && munmap(shared, 4096) == 0 && close(memory) == 0, "shared memory transfer");
    puts("PASS: Binder fd and shared memory transfer.");
    puts("PASS: Binder nodes transferred to third Task.");
    puts("PASS: Binder request and reply.");
}

struct Blocked_reader {
    int fd;
    int entered;
};

static void *blocked_reader(void *arg)
{
    struct Blocked_reader *reader = arg;
    uint32_t enter = BC_ENTER_LOOPER;
    exchange(reader->fd, &enter, sizeof(enter), NULL, 0);
    unsigned char reply[256];
    struct binder_write_read io = {.read_buffer = (uintptr_t)reply, .read_size = sizeof(reply)};
    __atomic_store_n(&reader->entered, 1, __ATOMIC_RELEASE);
    require(ioctl(reader->fd, BINDER_WRITE_READ, &io) == -1 && errno == EBADF, "reader after close");
    return NULL;
}

static void check_reader_close(int fd)
{
    // 最後のopen descriptionは残る。複製した番号のcloseでも待機中のreadを解除する。
    struct Blocked_reader reader = {.fd = dup(fd)};
    pthread_t worker;
    require(reader.fd >= 0 && !pthread_create(&worker, NULL, blocked_reader, &reader), "start reader");
    while (!__atomic_load_n(&reader.entered, __ATOMIC_ACQUIRE))
        usleep(1000);
    usleep(10000);
    require(!close(reader.fd) && !pthread_join(worker, NULL), "close blocked reader");
    puts("PASS: Binder blocked reader wakes on descriptor close.");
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
        check_reader_close(fd);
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
