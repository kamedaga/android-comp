#include "binder_device.h"
#include <l4/re/env>

namespace Capcomp::Binder {
// 参照の寿命はhandle番号より短い。最後のstrong参照を手放すときに
// Binder_ref::collectが対応を切り、次の送信先には必ず別の領域を渡す。
std::shared_ptr<Local_dataspace> Transfer_cache::prepare(Binder_ref &ref, L4::Cap<L4Re::Mem_alloc> allocator,
                                                         size_t size, bool sync)
{
    if (sending && sending.use_count() != 1)
        return {};
    if (sending && sync == sending_sync && sending->size >= size && ref.transfer.lock() == sending)
        return sending;

    auto next = std::make_shared<Local_dataspace>();
    auto bytes = (size + Page_size - 1) & ~(Page_size - 1);
    if (!allocator.is_valid() || next->allocate(bytes, allocator) < 0)
        return {};
    sending = std::move(next);
    sending_sync = sync;
    ref.transfer = sending;
    return sending;
}

// 送信元の番号ではなく、今回受け取ったCapabilityの一致で再利用を決める。
// onewayは読取り専用。同期呼出しだけ要求のコピー後に同じ領域へ返信を書ける。
std::shared_ptr<Local_dataspace> Transfer_cache::map(L4Re::Util::Unique_cap<void> &slot, size_t size, bool sync)
{
    auto task = L4Re::Env::env()->task();
    if (receiving && sync == receiving_sync && receiving->size >= size
        && l4_error(task->cap_equal(receiving->cap.get(), slot.get())) > 0)
        return receiving;

    auto next = std::make_shared<Local_dataspace>();
    next->cap = L4Re::Util::Unique_cap<L4Re::Dataspace>(L4::Cap<L4Re::Dataspace>(slot.release().cap()));
    L4Re::Dataspace::Stats stats{};
    if (next->cap->info(&stats) < 0 || stats.size < size || stats.size > Limit
        || (sync && !stats.flags.w())
        || next->attach(stats.size, sync ? L4Re::Rm::F::RW : L4Re::Rm::F::R) < 0)
        return {};
    receiving = std::move(next);
    receiving_sync = sync;
    return receiving;
}
}
