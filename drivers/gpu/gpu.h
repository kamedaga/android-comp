#pragma once
#include "transport.h"
#include <algorithm>
#include <cstdio>

namespace Gpu_driver {
constexpr unsigned Width = 960, Height = 540;
constexpr unsigned Frame_bytes = Width * Height * 4;
constexpr unsigned Resource = 1;
enum Command : uint32_t {
  Display_info = 0x100, Create_2d = 0x101, Unref = 0x102, Set_scanout = 0x103, Flush = 0x104,
  Transfer = 0x105, Attach_backing = 0x106, Capset_info = 0x108,
  Get_capset = 0x109, Context_create = 0x200, Context_destroy = 0x201,
  Context_attach = 0x202, Context_detach = 0x203, Create_3d = 0x204,
  Transfer_3d = 0x205, Download_3d = 0x206, Submit_3d = 0x207,
  Ok = 0x1100, Display_reply = 0x1101, Capset_reply = 0x1102, Caps_reply = 0x1103
};

// capset v1は308バイト。末尾にamd64の8バイト境界用の余白を足さない。
#pragma pack(push, 4)
struct Header { uint32_t type, flags; uint64_t fence; uint32_t context, ring; };
struct Empty { Header header; };
struct Rect { uint32_t x, y, width, height; };
constexpr Rect Screen{0, 0, Width, Height};
struct Display { Rect rect; uint32_t enabled, flags; };
struct Displays { Header header; Display outputs[16]; };
struct Capset { Header header; uint32_t id, version, size, padding; };
struct Query { Header header; uint32_t index, padding; };
struct Create { Header header; uint32_t resource, format, width, height; };
struct Attach {
  Header header;
  uint32_t resource, count;
  uint64_t address;
  uint32_t length, padding;
};
struct Scanout { Header header; Rect rect; uint32_t output, resource; };
struct Upload { Header header; Rect rect; uint64_t offset; uint32_t resource, padding; };
struct Update { Header header; Rect rect; uint32_t resource, padding; };

struct Caps {
  Header header;
  uint32_t version, sampler[16], render[16], depth[16], vertex[16], features;
  uint32_t glsl, layers, streams, dual_targets, targets, samples, primitives;
  uint32_t texels, uniforms, viewports, gather;
};
static_assert(sizeof(Caps) == sizeof(Header) + 308);

struct Context { Header header; uint32_t length, flags; char name[64]; };
struct Reference { Header header; uint32_t resource, padding; };
struct Resource3d {
  Header header;
  uint32_t id, target, format, bind, width, height, depth, layers;
  uint32_t last_level, samples, flags, padding;
};
struct Transfer3d {
  Header header;
  uint32_t x, y, z, width, height, depth;
  uint64_t offset;
  uint32_t resource, level, stride, layer_stride;
};
#pragma pack(pop)

class Gpu
{
  Transport device{Frame_bytes};
  uint64_t fence = 0;

  // ホストでの処理完了まで待ってから同じ画素領域を上書きする。
  Header command(Command type, unsigned context = 0)
  {
    return {type, 1, ++fence, context, 0};
  }

  template<typename Request>
  bool execute(Request const &request, unsigned bytes = sizeof(Request))
  {
    Header reply{};
    auto size = device.submit(&request, bytes, &reply, sizeof reply);
    return size == sizeof reply && reply.type == Ok && (reply.flags & 1) && reply.fence == fence;
  }

  template<typename Reply = Empty, typename Request>
  Reply send(Request const &request, Command expected = Ok, unsigned bytes = sizeof(Request))
  {
    Reply reply{};
    unsigned size = device.submit(&request, bytes, &reply, sizeof reply);
    auto const &h = reply.header;
    if (size != sizeof reply || h.type != expected || !(h.flags & 1) || h.fence != fence) {
      printf("GPU command=%x reply=%x size=%u flags=%x fence=%lu\n",
             request.header.type,
             h.type, size, h.flags, static_cast<unsigned long>(h.fence));
      require(false, "Invalid GPU reply");
    }
    return reply;
  }

public:
  void run()
  {
    auto displays = send<Displays>(Empty{command(Display_info)}, Display_reply);
    auto &output = displays.outputs[0];
    require(output.enabled, "Scanout 0 is disabled");
    printf("GPU scanout 0: %ux%u\n", output.rect.width, output.rect.height);
    serve();
  }

private:
  void serve();
};
}
