#include "gpu.h"
#include <gpu_protocol.h>
#include <l4/re/error_helper>
#include <l4/sys/ipc_gate>
#include <l4/sys/irq>
#include <l4/sys/factory>
#include <l4/sys/thread>
#include <l4/re/util/unique_cap>
#include <cerrno>
#include <cstring>
#include <map>
#include <deque>
#include <set>

namespace Gpu_driver {
using namespace Gpu_ipc;

namespace {
enum : unsigned { Render = 4, Scanout_only = 8, Allocate_only = 12, Open = 16, Deleted = 20 };
// Image gates and session gates must never carry the same kernel label.
constexpr l4_umword_t Session_label = 1UL << 32;

struct Dma_pool {
  L4Re::Util::Unique_cap<L4Re::Dataspace> memory;
  uint64_t dma = 0;
};

struct Session {
  L4Re::Util::Unique_del_cap<L4::Ipc_gate> gate;
  std::map<unsigned, Dma_pool> pools;
  std::map<unsigned, unsigned> resources;
  void *data = nullptr;
  std::set<unsigned> imported;
};

struct Buffer { unsigned bytes, width, height; };
}

void Gpu::serve()
{
  auto *env = L4Re::Env::env();
  auto gate = L4Re::chkcap(env->get_cap<L4::Ipc_gate>("drm"));
  auto ds = L4Re::chkcap(env->get_cap<L4Re::Dataspace>("gpu_buffers"));
  require(device.virgl && ds->size() >= Buffer_bytes, "Virgl buffers unavailable");
  l4_addr_t shared = 0;
  L4Re::chksys(env->rm()->attach(&shared, Command_bytes,
                 L4Re::Rm::F::Search_addr | L4Re::Rm::F::RW, L4::Ipc::make_cap_rw(ds)));
  // 0番は従来の描画Task専用。他のTaskは最初のopenで個別に割り当てる。
  static std::deque<Session> clients(1);
  static std::map<unsigned, Buffer> buffers;
  clients[0].pools[0].dma = device.map_dma(ds, Buffer_bytes);
  clients[0].data = reinterpret_cast<void *>(shared);
  send(Context{command(Context_create, 1), 4, 0, "Mesa"});
  auto thread = L4::Ipc::make_cap(env->main_thread(), L4_CAP_FPAGE_RS);
  L4Re::chksys(l4_error(gate->bind_thread(thread, Render)));
  auto scanout = env->get_cap<L4::Ipc_gate>("scanout");
  auto alloc = env->get_cap<L4::Ipc_gate>("alloc");
  if (scanout.is_valid()) {
    L4Re::chksys(l4_error(scanout->bind_thread(thread, Scanout_only)));
    L4Re::chksys(l4_error(alloc->bind_thread(thread, Allocate_only)));
  }
  auto open = env->get_cap<L4::Ipc_gate>("gpu_open");
  L4Re::Util::Unique_del_cap<L4::Irq> deleted;
  if (open.is_valid()) {
    L4Re::chksys(l4_error(open->bind_thread(thread, Open)));
    // 描画中にTaskが終了しても、次のopenを待たずにDMA領域を回収する。
    deleted = L4Re::Util::make_unique_del_cap<L4::Irq>();
    require(deleted.is_valid() && l4_error(env->factory()->create(deleted.get())) >= 0 &&
            l4_error(deleted->bind_thread(thread, Deleted)) >= 0 &&
            l4_error(env->main_thread()->register_del_irq(deleted.get())) >= 0 &&
            !l4_ipc_error(deleted->unmask(), l4_utcb()), "GPU session notifications");
  }
  puts("GPU DRM service ready");

  unsigned displayed = 0;
  auto release = [&](unsigned id, unsigned context = 0) {
    if (id >= Shared_begin && id < Shared_end) {
      for (unsigned i = 0; i < clients.size(); ++i) {
        auto &attached = clients[i].imported;
        if (attached.count(id) && !execute(Reference{command(Context_detach, i + 1), id, 0}))
          return false;
        attached.erase(id);
      }
    } else
      execute(Reference{command(Context_detach, context), id, 0});
    if (!execute(Reference{command(Unref), id, 0}))
      return false;
    buffers.erase(id);
    return true;
  };

  auto acquire_pool = [&](Dma_pool &pool) -> long {
    if (pool.memory.is_valid()) return 0;
    auto memory = L4Re::Util::make_unique_cap<L4Re::Dataspace>();
    if (!memory.is_valid() ||
        env->mem_alloc()->alloc(Buffer_bytes, memory.get(), L4Re::Mem_alloc::Continuous) < 0 ||
        !device.try_map_dma(memory.get(), Buffer_bytes, pool.dma))
      return -ENOMEM;
    pool.memory = std::move(memory);
    return 0;
  };

  auto drop_pool = [&](Dma_pool &pool) {
    if (!pool.memory.is_valid()) return true;
    if (!device.unmap_dma(pool.dma, Buffer_bytes)) return false;
    pool = Dma_pool{};
    return true;
  };

  auto free_pool = [&](unsigned index, unsigned number) -> long {
    auto &client = clients[index];
    auto pool = client.pools.find(number);
    if (!number || pool == client.pools.end()) return -EINVAL;
    auto next = client.resources.lower_bound(number * Pool_pages);
    if (next != client.resources.end() && pool_index(next->first) == number) return -EBUSY;
    if (!drop_pool(pool->second)) return -EIO;
    client.pools.erase(pool);
    return 0;
  };

  // Task終了時にはcloseが来ない。最後のgate参照が消えた枠だけを再利用する。
  auto retire = [&](unsigned i) {
    auto &client = clients[i];
    if (!client.data) return true;
    while (!client.resources.empty()) {
      auto it = client.resources.begin();
      if (!release(it->second, i + 1)) return false;
      client.resources.erase(it);
    }
    if (!execute(Empty{command(Context_destroy, i + 1)})) return false;
    for (auto &[number, pool] : client.pools)
      if (!drop_pool(pool)) return false;
    env->rm()->detach(client.data, nullptr);
    client = Session{};
    printf("GPU closed render session %u\n", i);
    return true;
  };

  auto connect = [&]() -> long {
    for (unsigned i = 1; i < UINT32_MAX; ++i) {
      if (i == clients.size()) clients.emplace_back();
      auto &client = clients[i];
      if (client.gate.is_valid() && l4_error(env->task()->cap_valid(client.gate.get())) != 0)
        continue;
      if (!retire(i)) continue;
      auto channel = L4Re::Util::make_unique_del_cap<L4::Ipc_gate>();
      auto &pool = client.pools[0];
      if (!channel.is_valid() ||
          l4_error(env->factory()->create_gate(channel.get(), env->main_thread(), Session_label + 4 * i)) < 0 ||
          acquire_pool(pool) < 0)
        return -ENOMEM;
      l4_addr_t data = 0;
      if (env->rm()->attach(&data, Command_bytes, L4Re::Rm::F::Search_addr | L4Re::Rm::F::RW,
                            L4::Ipc::make_cap_rw(pool.memory.get())) < 0) {
        drop_pool(pool);
        return -ENOMEM;
      }
      if (!execute(Context{command(Context_create, i + 1), 4, 0, "Mesa"})) {
        env->rm()->detach(reinterpret_cast<void *>(data), nullptr);
        drop_pool(pool);
        return -EIO;
      }
      client.data = reinterpret_cast<void *>(data);
      client.gate = std::move(channel);
      printf("GPU opened render session %u\n", i);
      return i;
    }
    return -ENOSPC;
  };

  // 画像そのものはGPUに保持する。CPU用のbackingやコマンド領域を他のTaskへ渡さない。
  // アプリ切替中は合成側が以前の画像も保持する。小さな画像にも最大画像と
  // 同じ枠を使わせず、共有画像の実際の RGBA バイト数に対して上限を設ける。
  constexpr unsigned Image_budget = 512 * 1024 * 1024;
  unsigned image_bytes = 0;
  static std::deque<L4Re::Util::Unique_del_cap<L4::Ipc_gate>> images;
  auto allocate = [&](Request const &r) -> long {
    auto const &v = r.resource;
    constexpr unsigned Rgba = 67, Rgbx = 134;
    constexpr unsigned Bind = (1u << 18) | (1u << 3) | (1u << 1);
    if (v.target != 2 || !v.width || !v.height || v.width > Max_dimension || v.height > Max_dimension ||
        (v.format != Rgba && v.format != Rgbx) ||
        v.depth != 1 || v.layers != 1 || v.last_level || v.samples || v.flags != 0 ||
        v.bind != Bind || r.size != v.width * v.height * 4 || r.size > Max_image_bytes)
      return -EINVAL;
    unsigned id = Shared_end;
    for (unsigned i = Shared_begin; i - Shared_begin < images.size(); ++i) {
      auto &token = images[i - Shared_begin];
      // 最後の fd や FB が閉じられた画像だけを回収する。走査中の画像は残す。
      if (displayed == i || (token.is_valid() && l4_error(env->task()->cap_valid(token.get())) != 0))
        continue;
      if (auto it = buffers.find(i); it != buffers.end()) {
        unsigned bytes = it->second.bytes;
        if (!release(i)) return -EIO;
        image_bytes -= bytes;
        token.reset();
      }
      if (id == Shared_end) id = i;
      // 容量が不足する場合は空き ID を見つけても回収を続ける。
      if (r.size <= Image_budget - image_bytes) break;
    }
    if (r.size > Image_budget - image_bytes) return -ENOSPC;
    if (id == Shared_end) {
      if (images.size() == Shared_end - Shared_begin) return -ENOSPC;
      id = Shared_begin + images.size();
      images.emplace_back();
    }
    auto next = L4Re::Util::make_unique_del_cap<L4::Ipc_gate>();
    if (!next.is_valid() || l4_error(env->factory()->create_gate(next.get(), env->main_thread(), id * 4)) < 0)
      return -ENOMEM;
    if (!execute(Resource3d{command(Create_3d), id, 2, v.format, Bind, v.width, v.height, 1, 1, 0, 0, 0, 0}))
      return -EIO;
    // 画像のgateを提示したコンテキストだけにImport時に接続する。
    buffers[id] = {r.size, v.width, v.height};
    image_bytes += r.size;
    images[id - Shared_begin] = std::move(next);
    printf("GPU allocated DMA-BUF resource %u\n", id);
    return id;
  };

  unsigned next_resource = Resource;
  auto dispatch = [&](unsigned index, Request r) -> long {
    auto &client = clients[index];
    auto data = client.data;
    unsigned ctx = index + 1;
    if (r.op == Op::Caps) {
      if (r.id != 1 && r.id != 2)
        return -EINVAL;
      auto info = send<Capset>(Query{command(Capset_info), r.id - 1, 0}, Capset_reply);
      if (info.id != r.id || r.offset > info.version || info.size > 4096 - sizeof(Header))
        return -EINVAL;
      Query query{command(Get_capset), r.id, r.offset};
      auto *reply = static_cast<Header *>(device.buffer);
      auto size = device.submit(&query, sizeof query, reply, sizeof(Header) + info.size);
      if (size < sizeof(Header) || reply->type != Caps_reply || !(reply->flags & 1) || reply->fence != fence)
        return -EIO;
      memcpy(data, reply + 1, size - sizeof(Header));
      return size - sizeof(Header);
    }
    if (r.op == Op::Submit) {
      if (!r.size || r.size > Command_bytes || r.size % 4)
        return -EINVAL;
      // 共有メモリからはVirgl本体だけを読み、VirtIOヘッダはTask側で作る。
      struct Batch { Header header; uint32_t size, padding; };
      auto *batch = static_cast<Batch *>(device.buffer);
      *batch = {command(Submit_3d, ctx), r.size, 0};
      memcpy(batch + 1, data, r.size);
      return execute(*batch, sizeof(Batch) + r.size) ? 0 : -EIO;
    }
    if (!r.id || r.id >= Shared_end)
      return -EINVAL;
    unsigned handle = r.id;
    auto local = client.resources.find(handle);
    if (r.op == Op::Create) {
      auto const &v = r.resource;
      if (handle >= Shared_begin || local != client.resources.end() || r.offset != pool_offset(handle))
        return -EINVAL;
      unsigned number = pool_index(handle);
      auto entry = client.pools.find(number);
      if (entry == client.pools.end()) return -EINVAL;
      auto &pool = entry->second;
      if ((!number && r.offset < Command_bytes) || (number && !pool.memory.is_valid()) ||
          !r.size || r.size > Buffer_bytes - r.offset || !v.width || !v.height)
        return -EINVAL;
      // Resource 1 is the boot framebuffer. Mesa embeds this ID in commands.
      do {
        if (++next_resource == Shared_begin) next_resource = Resource + 1;
      } while (buffers.count(next_resource));
      r.id = next_resource;
      if (!execute(Resource3d{command(Create_3d), r.id, v.target, v.format, v.bind,
                              v.width, v.height, v.depth, v.layers, v.last_level, v.samples, v.flags, 0}))
        return -EIO;
      if (!execute(Reference{command(Context_attach, ctx), r.id, 0}) ||
          !execute(Attach{command(Attach_backing), r.id, 1, pool.dma + r.offset, r.size, 0})) {
        release(r.id, ctx);
        return -EIO;
      }
      buffers[r.id] = {r.size, v.width, v.height};
      client.resources.emplace(handle, r.id);
      return r.id;
    }
    if (handle < Shared_begin) {
      if (local == client.resources.end()) return -ENOENT;
      r.id = local->second;
    }
    auto it = buffers.find(r.id);
    if (it == buffers.end()) return -ENOENT;
    auto const &bo = it->second;
    if (r.op == Op::Upload || r.op == Op::Download) {
      auto const &t = r.transfer;
      auto const &b = t.box;
      if (t.offset >= bo.bytes || b.x > bo.width || b.width > bo.width - b.x ||
          b.y > bo.height || b.height > bo.height - b.y)
        return -EINVAL;
      return execute(Transfer3d{command(r.op == Op::Upload ? Transfer_3d : Download_3d, ctx),
                      b.x, b.y, b.z, b.width, b.height, b.depth, t.offset, r.id, t.level,
                      t.stride, t.layer_stride}) ? 0 : -EIO;
    }
    if (r.op == Op::Display) {
      if (bo.width != Width || bo.height != Height)
        return -EINVAL;
      if (!execute(Scanout{command(Set_scanout), Screen, 0, r.id}))
        return -EIO;
      bool first_frame = !displayed;
      displayed = r.id;
      if (!execute(Update{command(Flush), Screen, r.id, 0}))
        return -EIO;
      // 毎フレーム同期出力すると次の描画までシリアル転送を待たせてしまう。
      if (first_frame)
        printf("GPU DRM scanout %ux%u, resource %u\n", Width, Height, r.id);
      return 0;
    }
    if (r.op == Op::Close && local != client.resources.end()) {
      if (r.id == displayed) return -EBUSY;
      if (!release(r.id, ctx)) return -EIO;
      client.resources.erase(local);
      return 0;
    }
    return -EINVAL;
  };

  auto slot = L4Re::Util::make_unique_cap<void>();
  require(slot.is_valid(), "GPU receive slot");
  for (;;) {
    auto br = l4_utcb_br();
    br->bdr = 0;
    br->br[0] = slot.get().cap() | L4_RCV_ITEM_SINGLE_CAP | L4_RCV_ITEM_LOCAL_ID;
    br->br[1] = 0;
    l4_umword_t label;
    auto tag = l4_ipc_wait(l4_utcb(), &label, L4_IPC_NEVER);
    if (l4_msgtag_has_error(tag))
      continue;
    label &= ~3UL;
    // used.index の更新を先に観測した場合、完了割り込みはここに届く。
    if (label == Transport::Irq_label) {
      device.acknowledge_irq();
      continue;
    }
    if (label == Deleted && deleted.is_valid()) {
      for (unsigned i = 1; i < clients.size(); ++i)
        if (clients[i].data && (!clients[i].gate.is_valid() ||
            l4_error(env->task()->cap_valid(clients[i].gate.get())) == 0))
          retire(i);
      deleted->unmask();
      continue;
    }
    bool dynamic = label > Session_label && (label - Session_label) / 4 < clients.size();
    unsigned index = dynamic ? (label - Session_label) / 4 : 0;
    auto &client = clients[index];
    bool render = label == Render || (dynamic && client.data);
    long result = -EINVAL;
    unsigned reply_items = 0, reply_words = 0;
    // 自Taskのgateはラベルだけ届く。別のcapが実際に写像された場合だけslotを破棄する。
    bool mapped = false;
    if (l4_msgtag_items(tag) && l4_msgtag_words(tag) + 2 <= L4_UTCB_GENERIC_DATA_SIZE) {
      auto item = l4_utcb_mr()->mr + l4_msgtag_words(tag);
      mapped = L4::Ipc::Snd_fpage(item[0], item[1]).cap_received();
    }
    auto mr = l4_utcb_mr()->mr;
    if (l4_msgtag_label(tag) == Protocol && l4_msgtag_words(tag) == Words) {
      Request request;
      memcpy(&request, mr, sizeof request);
      auto op = request.op;
      if (label == Open && op == Op::Open && !l4_msgtag_items(tag)) {
        result = connect();
        if (result > 0) {
          mr[0] = l4_map_obj_control(0, L4_MAP_ITEM_MAP);
          mr[1] = clients[result].gate.get().fpage(L4_CAP_FPAGE_R).raw;
          reply_items = 1;
        }
      } else if (dynamic && render && op == Op::Buffers && !l4_msgtag_items(tag) &&
                 request.id < Shared_begin / Pool_pages) {
        auto &pool = client.pools[request.id];
        result = acquire_pool(pool);
        if (result < 0 && request.id) client.pools.erase(request.id);
        if (!result) {
          mr[0] = l4_map_obj_control(0, L4_MAP_ITEM_MAP);
          mr[1] = pool.memory.get().fpage(L4_CAP_FPAGE_RW).raw;
          reply_items = 1;
        }
      } else if (dynamic && render && op == Op::Release_pool && !l4_msgtag_items(tag)) {
        result = free_pool(index, request.id);
      } else if (label == Allocate_only && op == Op::Allocate && !l4_msgtag_items(tag)) {
        result = allocate(request);
        if (result >= Shared_begin) {
          mr[0] = l4_map_obj_control(0, L4_MAP_ITEM_MAP);
          mr[1] = images[result - Shared_begin].get().fpage(L4_CAP_FPAGE_R).raw;
          reply_items = 1;
        }
      } else if (l4_msgtag_items(tag) == 1 && (label == Scanout_only || render)) {
        // 番号は申告値を使わず、カーネルが返した自Taskのgateラベルから復元する。
        L4::Ipc::Snd_fpage item(mr[Words], mr[Words+1]);
        auto id = item.data() >> 2;
        if (item.id_received() && id >= Shared_begin && id < Shared_end && buffers.count(id)) {
          if (op == Op::Import && request.size == buffers[id].bytes) {
            // 寸法も割当時の記録から返す。fdに画像のIDやレイアウトを埋め込まない。
            auto &attached = client.imported;
            if (!render || attached.count(id) || execute(Reference{command(Context_attach, index + 1), unsigned(id), 0})) {
              if (render) attached.insert(id);
              mr[0] = buffers[id].width;
              mr[1] = buffers[id].height;
              reply_words = 2;
              result = id;
            } else result = -EIO;
          } else if (label == Scanout_only && op == Op::Display && request.id == id)
            result = dispatch(index, request);
        }
      } else if (render && !l4_msgtag_items(tag) &&
                 (op == Op::Caps || op == Op::Submit || request.id < Shared_begin) &&
                 (op != Op::Display || (index == 0 && !scanout.is_valid()))) {
        result = dispatch(index, request);
      }
    }
    auto reply = l4_ipc_reply(L4_INVALID_CAP, l4_utcb(), l4_msgtag(result, reply_words, reply_items, 0),
                              l4_timeout(L4_IPC_TIMEOUT_0, L4_IPC_TIMEOUT_NEVER));
    if (reply_items && (label == Open || label == Allocate_only)) {
      auto &token = label == Open ? clients[result].gate : images[result - Shared_begin];
      // 返信で受信側の参照ができてからドライバ自身の参照を除く。
      if (l4_msgtag_has_error(reply) || l4_error(token->dec_refcnt(1)) < 0)
        token.reset();
    }
    if (mapped) {
      slot.reset();
      slot = L4Re::Util::make_unique_cap<void>();
      require(slot.is_valid(), "GPU receive slot");
    }
  }
}
}
