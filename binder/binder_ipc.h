#pragma once

#include "binder_protocol.h"
#include "../include/credentials.h"

namespace Capcomp::Binder {
// binder-comp.so 内部のファイル間で使う関数。デバイスの入口は binder_device.h を参照。
enum class Fast_sync_status { Ok, Failed, Retry };

// IPC中に別スレッドが最後のstrong参照を手放しても、送信先のgateは保持する。
// 生成・破棄はFilesロック下。ロック解放中にrefsが再配置され得るので番号で引き直す。
class Target_pin {
    Binder_objects &objects;
    uint32_t handle;
public:
    Target_pin(Binder_device &device, uint32_t handle) : objects(device.objects), handle(handle)
    {
        if (handle)
            ++objects.refs[handle - 1].buffer_strong;
    }

    Target_pin(Target_pin const &) = delete;
    Target_pin &operator=(Target_pin const &) = delete;

    ~Target_pin()
    {
        if (handle) {
            auto &ref = objects.refs[handle - 1];
            --ref.buffer_strong;
            ref.collect();
        }
    }
};

// 通常の要求・返信と、送信中に使うgateの管理
uint64_t allocate_label();
long make_gate(Binder_device &device, Owned_gate &gate, uint64_t label, bool monitor,
               L4::Cap<L4::Thread> target = L4::Cap<L4::Thread>());
// 大きい同期RPCだけ、チャネルの転送領域とゲスト写像を保持してコピーする。
// 呼び出し側はロック復帰後にチャネルが同じ接続を指すことを再確認する。
inline bool copy_sync_payload(Address_space &space, Local_dataspace &buffer,
                              Transaction const &transaction)
{
    return with_guest_memory(space, [&](Guest_access const &access) {
        return access.copy_in(buffer.data, transaction.data, transaction.data_size);
    });
}

long make_route(Binder_device &device, Looper &state);
bool alive(Gate gate);
bool recheck_target(Binder_device &device, uint32_t handle, uint32_t owner, Gate &target);

// 通常経路でのParcelの符号化・復元とFD転送
long encode(Thread_state &thread, Binder_device &device, Transaction const &transaction,
            std::vector<Gate> caps, Message &message, size_t extra, uint32_t destination = 0);
bool decode(Process_state &process, Fd_table &table, Binder_device &device,
            Message &message, unsigned credentials, Transaction &transaction, bool accepts_fds, size_t context_size = 0);
bool receive_reply(Process_state &process, Fd_table &table, Binder_device &device,
                   Message &message, unsigned credentials, Call &call);

// 受信スレッド、資格情報、受信したIPCの振り分け
L4::Cap<Launcher> launcher();
L4::Cap<L4::Ipc_gate> credential_client(uint32_t owner = 1);
long bind_credentials(Binder_device &device);
Credential const *find_credential(Binder_device const &device, uint64_t label);
void check_deletions(Binder_device &device);
Received_gate take_gate(Binder_device &device, Message const &message, unsigned index);

// 高速経路のチャネル確立、バッファと転送対象の登録
bool receive_channel_control(Process_state &process, Binder_device &device, Message const &message, Reply_out &out);
Server_channel *find_server_channel(Binder_device &device, uint64_t label);
std::shared_ptr<Server_channel> find_server_channel_by_id(Binder_device &device, uint32_t id, uint32_t gen);
std::shared_ptr<Client_channel> get_or_setup_channel(
    Binder_device &device, Looper &state, Gate &target, Gate credential, uint32_t owner, uint32_t handle);
bool ensure_channel_sync_ds(Binder_device &device, Client_channel &ch,
                            Gate &target, uint32_t handle);
bool ensure_channel_ring_ds(Binder_device &device, Client_channel &ch,
                            Gate &target, uint32_t handle, size_t msg_size);
bool ensure_channel_bound_node(Binder_device &device, Client_channel &ch, Gate &target,
                               uint32_t handle, uint64_t ref_gen, uint32_t &out_slot);
bool ensure_channel_bound_object(Binder_device &device, Client_channel &ch, Gate &target,
                                 uint32_t handle, Binder_node const &node, uint32_t &out_slot);
bool ensure_channel_bound_fd(Thread_state &thread, Binder_device &device, Client_channel &ch,
                             Gate &target, uint32_t handle, std::shared_ptr<File_description> const &file,
                             uint32_t &out_slot, uint32_t &out_gen);
bool rebind_channel_worker(Binder_device &device, Client_channel &ch, Gate &target, uint32_t handle);

// onewayリングの送受信と通常キューへの引き継ぎ
uint64_t published_head(Server_channel const &ch);
bool drain_channel_ring_to_queue(Process_state &process, Binder_device &device,
                                 Server_channel &ch, size_t max_items = SIZE_MAX);
bool bound_to(Server_channel const &ch, uint64_t node);
bool drain_before_enqueue(Process_state &process, Binder_device &device, uint64_t oneway_node = 0);
long try_fast_oneway(Thread_state &thread, Binder_device &device, Looper &state,
                     Transaction const &transaction, Gate target, Gate credential,
                     uint32_t owner, uint32_t handle, uint64_t ref_gen, bool &handled);

// 直接配送する同期RPCと返信待ち
Fast_sync_status handle_fast_sync_request(Process_state &process, Fd_table &table,
                                          Binder_device &device,
                                          Message const &message, Request &req, Server_channel *&out_ch);
bool handle_fast_reply_message(Process_state &process, Binder_device &device,
                               Message const &message, Call &call);
long try_fast_sync(Thread_state &thread, Binder_device &device, Looper &state,
                   Transaction const &transaction, Gate target, Gate credential,
                   uint32_t owner, uint32_t handle, bool can_wait, bool &handled);
}
