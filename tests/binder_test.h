#pragma once
#include <errno.h>
#include <linux/android/binder.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>

static void require(int ok, const char *message)
{
    if (!ok) {
        fprintf(stderr, "FAIL: Binder %s (errno=%d)\n", message, errno);
        exit(1);
    }
}

static size_t exchange(int fd, const void *command, size_t length, unsigned char *reply, size_t capacity)
{
    struct binder_write_read io = {
        .write_size = length, .write_buffer = (uintptr_t)command,
        .read_size = capacity, .read_buffer = (uintptr_t)reply,
    };
    require(ioctl(fd, BINDER_WRITE_READ, &io) == 0 && io.write_consumed == length, "write/read");
    return io.read_consumed;
}

struct __attribute__((packed)) Transaction_command {
    uint32_t command;
    struct binder_transaction_data data;
};
struct __attribute__((packed)) Free_command {
    uint32_t command;
    uint64_t address;
};

struct __attribute__((packed)) Ref_command {
    uint32_t command, handle;
};
struct __attribute__((packed)) Ack_command {
    uint32_t command;
    struct binder_ptr_cookie object;
};

struct Notices {
    unsigned weak, strong, releases, decrefs, spawns;
};

static void free_buffer(int fd, struct binder_transaction_data data)
{
    struct Free_command request = {BC_FREE_BUFFER, data.data.ptr.buffer};
    exchange(fd, &request, sizeof(request), NULL, 0);
}

static uint32_t events(int fd, unsigned char *reply, size_t length,
                       struct binder_transaction_data *data, struct Notices *notices)
{
    uint32_t event = 0;
    for (size_t offset = 0; offset < length;) {
        uint32_t command;
        require(length - offset >= sizeof(command), "command size");
        memcpy(&command, reply + offset, sizeof(command));
        offset += sizeof(command);
        switch (command) {
        case BR_SPAWN_LOOPER:
            require(notices && !notices->spawns, "spawn once");
            ++notices->spawns;
            break;
        case BR_NOOP:
        case BR_TRANSACTION_COMPLETE:
            break;
        case BR_TRANSACTION:
        case BR_REPLY:
            require(data && !event && length - offset >= sizeof(*data), "transaction size");
            memcpy(data, reply + offset, sizeof(*data));
            offset += sizeof(*data);
            event = command;
            break;
        case BR_INCREFS:
        case BR_ACQUIRE:
        case BR_RELEASE:
        case BR_DECREFS: {
            struct binder_ptr_cookie object;
            require(notices && length - offset >= sizeof(object), "node reference event");
            memcpy(&object, reply + offset, sizeof(object));
            offset += sizeof(object);
            require((object.ptr == 0x1000 || object.ptr == 0x2000)
                    && object.cookie == object.ptr + 8, "node identity");
            if (command == BR_INCREFS || command == BR_ACQUIRE) {
                struct Ack_command ack = {command == BR_INCREFS ? BC_INCREFS_DONE : BC_ACQUIRE_DONE, object};
                exchange(fd, &ack, sizeof(ack), NULL, 0);
                if (command == BR_INCREFS) ++notices->weak;
                else ++notices->strong;
            } else if (command == BR_RELEASE) ++notices->releases;
            else ++notices->decrefs;
            break;
        }
        case BR_FAILED_REPLY:
        case BR_DEAD_REPLY:
            event = command;
            break;
        default:
            require(0, "unexpected Binder event");
        }
    }
    return event;
}

static uint32_t call(int fd, uint32_t command, uint32_t handle, uint32_t code, uint32_t flags,
                     const void *payload, size_t size, const binder_size_t *offsets, size_t count,
                     struct binder_transaction_data *data, struct Notices *notices)
{
    struct Transaction_command request = {command, {.target.handle = handle, .code = code, .flags = flags,
        .sender_pid = 999, .sender_euid = 999, .data_size = size, .offsets_size = count * sizeof(*offsets),
        .data.ptr.buffer = (uintptr_t)payload, .data.ptr.offsets = (uintptr_t)offsets}};
    unsigned char reply[256];
    size_t length = exchange(fd, &request, sizeof(request), reply, sizeof(reply));
    uint32_t event = events(fd, reply, length, data, notices);
    while (!event && command == BC_TRANSACTION && !(flags & TF_ONE_WAY)) {
        length = exchange(fd, NULL, 0, reply, sizeof(reply));
        event = events(fd, reply, length, data, notices);
    }
    return event;
}
