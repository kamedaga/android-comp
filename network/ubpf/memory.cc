#include <l4/re/env>
#include <l4/re/mem_alloc>
#include <l4/re/util/cap_alloc>
#include <sys/mman.h>
#include <cerrno>

using Ds = L4::Cap<L4Re::Dataspace>;
using F = L4Re::Rm::F;

static void release(Ds ds)
{
    L4Re::Util::cap_alloc.free(ds, L4Re::This_task, L4_FP_ALL_SPACES);
}

static long attach(void *addr, size_t size, Ds ds, int prot)
{
    auto flags = F::In_area | F::R;
    if (prot & PROT_WRITE)
        flags |= F::W;
    if (prot & PROT_EXEC)
        flags |= F::X;
    auto rights = prot & PROT_WRITE ? L4_CAP_FPAGE_RW : L4_CAP_FPAGE_R;
    return L4Re::Env::env()->rm()->attach(&addr, size, flags, L4::Ipc::make_cap(ds, rights));
}

// uBPFは命令列と生成コードをそれぞれ独立した匿名RW領域に置く。
extern "C" void *ubpf_l4_mmap(void *addr, size_t size, int prot, int flags, int fd, off_t offset)
{
    if (addr || prot != (PROT_READ | PROT_WRITE) ||
        flags != (MAP_PRIVATE | MAP_ANONYMOUS) || fd != -1 || offset) {
        errno = EINVAL;
        return MAP_FAILED;
    }

    auto env = L4Re::Env::env();
    auto ds = L4Re::Util::cap_alloc.alloc<L4Re::Dataspace>();
    if (ds.is_valid()) {
        size = l4_round_page(size);
        // 保護変更中も同じ番地を維持するため、写像と独立に予約する。
        if (env->mem_alloc()->alloc(size, ds) >= 0 &&
            env->rm()->reserve_area(&addr, size, F::Search_addr) >= 0) {
            if (attach(addr, size, ds, prot) >= 0)
                return addr;
            env->rm()->free_area(reinterpret_cast<l4_addr_t>(addr));
        }
        release(ds);
    }
    errno = ENOMEM;
    return MAP_FAILED;
}

extern "C" int ubpf_l4_mprotect(void *addr, size_t size, int prot)
{
    if (prot != PROT_READ && prot != (PROT_READ | PROT_EXEC) &&
        prot != (PROT_READ | PROT_WRITE)) {
        errno = EINVAL;
        return -1;
    }

    // L4ReのVFSはRX指定で成功を返すだけなので、古い写像を外してから張り直す。
    Ds ds;
    if (L4Re::Env::env()->rm()->detach(addr, &ds) < 0) {
        errno = EINVAL;
        return -1;
    }
    if (attach(addr, l4_round_page(size), ds, prot) >= 0)
        return 0;
    release(ds);
    // 予約は失敗時にも上流のmunmapまで残す。
    errno = ENOMEM;
    return -1;
}

extern "C" int ubpf_l4_munmap(void *addr, size_t)
{
    auto rm = L4Re::Env::env()->rm();
    Ds ds;
    long status = rm->detach(addr, &ds);
    if (status >= 0)
        release(ds);
    else if (status != -L4_ENOENT) {
        errno = EINVAL;
        return -1;
    }
    if (rm->free_area(reinterpret_cast<l4_addr_t>(addr)) >= 0)
        return 0;
    errno = EINVAL;
    return -1;
}
