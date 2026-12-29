#pragma once

#include "binder_objects.h"

namespace Capcomp::Binder {
using Gate = L4::Cap<L4::Ipc_gate>;
using Received_gate = L4Re::Util::Unique_cap<L4::Ipc_gate>;
using Owned_gate = L4Re::Util::Unique_del_cap<L4::Ipc_gate>;

// Oneway用SPSCリングの共有ヘッダ。producer/consumerのキャッシュラインを分離する。
constexpr size_t Ring_data_offset = 256;
constexpr uint32_t Ring_magic = 0x42494e44U;
constexpr uint32_t Ring_skip_size = 0xffffffffU;
constexpr size_t Fast_sync_limit = 64 * 1024;
constexpr size_t Fast_ring_initial = 16 * 1024;
constexpr size_t Fast_ring_medium = 128 * 1024;
constexpr size_t Fast_ring_large = 320 * 1024;

struct Ring_header {
    uint32_t magic;
    uint32_t capacity;
    uint32_t pad0[14];
    // 容量は2の累乗ではない。32ビットの折り返しで読み書き位置が飛ばないようにする。
    alignas(64) uint64_t head;
    uint32_t producer_closed;
    alignas(64) uint64_t tail;
    uint32_t server_sleeping;
    uint32_t consumer_closed;
};
static_assert(sizeof(Ring_header) <= Ring_data_offset, "Ring header fits before data");

struct Ring_entry {
    uint32_t code;
    uint32_t flags;
    uint32_t size;
    uint32_t node_slot;
};
static_assert(sizeof(Ring_entry) == 16, "Ring entry alignment");

struct Client_channel {
    struct Bound_node {
        uint32_t handle;
        uint64_t generation;
        uint32_t slot;
    };
    struct Bound_export {
        uint64_t node_label;
        uint32_t slot;
    };
    struct Bound_fd {
        std::weak_ptr<File_description> file;
        bool read_only = false;
        uint32_t generation = 0;
    };
    uint32_t owner = 0;
    uint32_t client_cpu = UINT32_MAX;
    l4_cap_idx_t credential = L4_INVALID_CAP;
    uint64_t reply_label = 0;
    Owned_gate reply_gate;
    Owned_gate fallback_gate;
    Received_gate server_channel_gate;
    Received_gate server_worker_gate;
    std::shared_ptr<Local_dataspace> sync_ds;
    std::shared_ptr<Local_dataspace> ring_ds;
    uint64_t ring_head = 0;
    uint32_t ring_cap = 0;
    uint8_t direct_streak = 0;
    uint8_t miss_streak = 0;
    bool ever_direct = false;
    bool needs_rebind = false;
    bool sync_busy = false;
    bool broken = false;
    std::vector<Bound_node> bound_nodes;
    std::vector<Bound_export> bound_exports;
    std::vector<Bound_fd> bound_fds;
};

struct Server_channel {
    static constexpr size_t Max_bound_nodes = 16;
    static constexpr size_t Max_bound_imports = 16;
    // チャネルごとの基本枠を保証し、追加枠だけをデバイス単位で共有する。
    static constexpr size_t Base_fds = 8;
    static constexpr size_t Extra_fds = 128;
    static constexpr size_t Max_bound_fds = Base_fds + Extra_fds;
    static_assert(Max_bound_fds <= 256); // 転送メタデータのslotは8ビット
    static constexpr size_t Max_channels = 128;
    struct Bound_import {
        uint32_t handle = 0;
        uint64_t generation = 0;
        uint32_t owner = 0;
    };
    struct Bound_server_fd {
        std::shared_ptr<File_description> desc;
        uint32_t generation = 0;
    };
    uint32_t id = 0;
    uint32_t generation = 0;
    bool active = false;
    uint32_t worker_tid = 0;
    uint32_t pool_gen = 0;
    uint32_t client_pid = 0;
    uint32_t client_cpu = UINT32_MAX;
    uint64_t credential_label = 0;
    Owned_gate gate;
    Received_gate reply_gate;
    Received_gate fallback_gate;
    Received_gate route_gate;
    std::shared_ptr<Local_dataspace> sync_ds;
    std::shared_ptr<Local_dataspace> ring_ds;
    uint64_t ring_tail = 0;
    uint32_t ring_cap = 0;
    bool ring_broken = false;
    bool needs_buffer = false;
    uint64_t bound_nodes[Max_bound_nodes]{};
    uint32_t bound_count = 0;
    Bound_import bound_imports[Max_bound_imports]{};
    uint32_t bound_import_count = 0;
    std::vector<Bound_server_fd> bound_fds;
};
}
