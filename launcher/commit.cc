#include "registry.h"

namespace Android_launcher {
// linux_commit は Factory の予約操作だけを公開する。Moe の親 Factory は
// Launcher が保持し、子 Factory の参照を最後に手放した時点で枠が戻る。
l4_ret_t Commit_server::op_create(L4::Factory::Rights, L4::Ipc::Cap<void> &reply,
                                  long type, L4::Ipc::Varg_list<> &&args)
{
    if (type != L4::Factory::Protocol)
        return -L4_EPERM;
    auto size = args.pop_front();
    if (!size.is_of_int() || size.value<long>() <= 0)
        return -L4_EINVAL;

    // 応答の送信までslotを維持する。送信に失敗した場合も次の要求で回収する。
    reply_slot = L4Re::Util::make_unique_cap<L4::Factory>();
    if (!reply_slot.is_valid())
        return -L4_ENOMEM;
    long error = l4_error(budget->create(reply_slot.get()) << size.value<long>() << "allow=");
    if (error < 0)
        return error;
    reply = L4::Ipc::Cap<void>(reply_slot.get(), L4_CAP_FPAGE_R, L4::Ipc::Cap<void>::Grant);
    return 0;
}

int enable_commit(lua_State *l)
{
    auto it = principals.find(luaL_checkinteger(l, 1));
    if (it == principals.end() || it->second->commit)
        return luaL_error(l, "Invalid commit owner");
    auto endpoint = Lua::check_cap(l, 2)->cap<L4::Rcv_endpoint>();
    auto server = std::make_unique<Commit_server>();
    server->budget = Lua::check_cap(l, 3)->cap<L4::Factory>();
    if (!Ned::foreign_server->registry()->register_obj(server.get(), endpoint.get()).is_valid())
        return luaL_error(l, "Cannot register commit server");
    it->second->commit = std::move(server);
    return 0;
}
}
