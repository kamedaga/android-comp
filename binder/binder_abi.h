#pragma once

#include <cstddef>
#include <cstdint>

namespace Capcomp {
struct Binder_flat_object {
    uint32_t type, flags;
    uint64_t pointer, cookie;
};
static_assert(sizeof(Binder_flat_object) == 24, "Linux amd64 flat_binder_object ABI");

constexpr uint32_t Binder_local = 0x73622a85, Binder_weak_local = 0x77622a85;
constexpr uint32_t Binder_remote = 0x73682a85, Binder_weak_remote = 0x77682a85;
constexpr uint32_t Binder_fd = 0x66642a85, Binder_accept_fds = 0x100;

namespace Binder {
// Linux amd64のBinder ABI。ホストのioctl定義には依存しない。
struct Write_read {
    uint64_t write_size, write_consumed, write_buffer;
    uint64_t read_size, read_consumed, read_buffer;
};
struct Transaction {
    uint64_t target, cookie;
    uint32_t code, flags;
    int32_t sender_pid;
    uint32_t sender_uid;
    uint64_t data_size, offsets_size, data, offsets;
};
using Flat_object = Binder_flat_object;
static_assert(sizeof(Write_read) == 48 && sizeof(Transaction) == 64 && sizeof(Flat_object) == 24,
              "Linux amd64 Binder ABI");

constexpr uint32_t command(unsigned direction, char type, unsigned number, unsigned bytes = 0)
{
    return (direction << 30) | (bytes << 16) | (unsigned(type) << 8) | number;
}
constexpr auto Write_read_ioctl = command(3, 'b', 1, sizeof(Write_read));
constexpr auto Version_ioctl = command(3, 'b', 9, 4);
constexpr auto Max_threads_ioctl = command(1, 'b', 5, 4);
constexpr auto Context_ioctl = command(1, 'b', 7, 4);
constexpr auto Context_ext_ioctl = command(1, 'b', 13, sizeof(Flat_object));
constexpr auto Spam_ioctl = command(1, 'b', 16, 4);
constexpr auto Thread_exit_ioctl = command(1, 'b', 8, 4);
constexpr auto Bc_transaction = command(1, 'c', 0, sizeof(Transaction));
constexpr auto Bc_transaction_sg = command(1, 'c', 17, sizeof(Transaction) + 8);
constexpr auto Bc_reply_sg = command(1, 'c', 18, sizeof(Transaction) + 8);
constexpr auto Bc_reply = command(1, 'c', 1, sizeof(Transaction));
constexpr auto Bc_free = command(1, 'c', 3, 8);
constexpr auto Bc_increfs = command(1, 'c', 4, 4);
constexpr auto Bc_acquire = command(1, 'c', 5, 4);
constexpr auto Bc_release = command(1, 'c', 6, 4);
constexpr auto Bc_decrefs = command(1, 'c', 7, 4);
constexpr auto Bc_increfs_done = command(1, 'c', 8, 16);
constexpr auto Bc_acquire_done = command(1, 'c', 9, 16);
constexpr auto Bc_register = command(0, 'c', 11);
constexpr auto Bc_watch = command(1, 'c', 14, 12);
constexpr auto Bc_clear = command(1, 'c', 15, 12);
constexpr auto Bc_done = command(1, 'c', 16, 8);
constexpr auto Br_spawn = command(0, 'r', 13);
constexpr auto Br_death = command(2, 'r', 15, 8);
constexpr auto Br_cleared = command(2, 'r', 16, 8);
constexpr auto Bc_enter = command(0, 'c', 12);
constexpr auto Bc_exit = command(0, 'c', 13);
constexpr auto Br_transaction = command(2, 'r', 2, sizeof(Transaction));
constexpr auto Br_transaction_secctx = command(2, 'r', 2, sizeof(Transaction) + sizeof(uint64_t));
constexpr uint32_t Security_context = 0x1000;
constexpr auto Br_reply = command(2, 'r', 3, sizeof(Transaction));
constexpr auto Br_complete = command(0, 'r', 6);
constexpr auto Br_dead = command(0, 'r', 5);
constexpr auto Br_failed = command(0, 'r', 17);

constexpr uint32_t One_way = 0x01;
// Java BinderのFLAG_COLLECT_NOTED_APP_OPSは受信側のParcel処理へそのまま渡す。
constexpr uint32_t Collect_noted_app_ops = 0x02;
constexpr uint32_t Status_code = 0x08;
constexpr uint32_t Accept_fds = 0x10;
constexpr uint32_t Clear_buf = 0x20;
constexpr uint32_t Transaction_flags = One_way | Collect_noted_app_ops | Status_code | Accept_fds | Clear_buf;
constexpr size_t Buffer_limit = 1024 * 1024;
}
}
