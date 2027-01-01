#include "platform.h"
#include "layout.h"
#include <sys/mman.h>
#include <fcntl.h>
#include <xf86drm.h>
#include <virtgpu_drm.h>
#include <virgl_hw.h>

namespace {
constexpr char Allocator[] = "android.hardware.graphics.allocator.IAllocator";
constexpr char Instance[] = "android.hardware.graphics.allocator.IAllocator/default";

int allocate_cpu(Layout const &image)
{
  int fd = memfd_create("gralloc", MFD_CLOEXEC | MFD_ALLOW_SEALING);
  if (fd < 0) return -1;
  if (ftruncate(fd, image.bytes()) ||
      fcntl(fd, F_ADD_SEALS, F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL)) {
    close(fd);
    return -1;
  }
  return fd;
}

int allocate_gpu(Layout const &image)
{
  int dev = open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
  if (dev < 0) return -1;
  drm_virtgpu_resource_create bo{};
  bo.target = 2; // PIPE_TEXTURE_2D
  bo.format = image.format == Layout::Rgbx8888 ? VIRGL_FORMAT_R8G8B8X8_UNORM
                                               : VIRGL_FORMAT_R8G8B8A8_UNORM;
  bo.bind = VIRGL_BIND_SCANOUT | VIRGL_BIND_RENDER_TARGET | VIRGL_BIND_SAMPLER_VIEW;
  bo.width = image.width;
  bo.height = image.height;
  bo.depth = bo.array_size = 1;
  // MesaのEGL描画先は下端が原点。CPU転送用のY_0_TOPは指定しない。
  bo.stride = image.width * 4;
  bo.size = image.bytes();
  int fd = -1;
  if (!drmIoctl(dev, DRM_IOCTL_VIRTGPU_RESOURCE_CREATE, &bo))
    drmPrimeHandleToFD(dev, bo.bo_handle, DRM_RDWR | DRM_CLOEXEC, &fd);
  // PRIME fdだけで画像を保持できるため、割り当て用のハンドルはここで閉じる。
  close(dev);
  return fd;
}

int32_t read_int(const AParcel *in)
{
  int32_t v;
  return AParcel_readInt32(in, &v) == STATUS_OK ? v : -1;
}

// Android 16の安定版IAllocator V2。1回の要求で1枚のバッファを返す。
binder_status_t allocate(AIBinder *, transaction_code_t code, const AParcel *in, AParcel *out)
{
  enum : transaction_code_t { Allocate2 = 2, IsSupported = 3, MapperSuffix = 4, Version = 16777215 };
  AParcel_writeInt32(out, 0);
  if (code == Version) return AParcel_writeInt32(out, 2);
  if (code == MapperSuffix) return AParcel_writeString(out, "virtio", 6);
  if (code != Allocate2 && code != IsSupported) return STATUS_UNKNOWN_TRANSACTION;
  if (read_int(in) != 1) return STATUS_BAD_VALUE;
  // BufferDescriptorInfoの先頭はサイズ、配列長、名前128バイト。
  int start = AParcel_getDataPosition(in);
  int size = read_int(in);
  if (size < 172 || size > 1024 || read_int(in) != 128 ||
      AParcel_setDataPosition(in, start+136) != STATUS_OK) return STATUS_BAD_VALUE;
  Layout image{};
  image.width = read_int(in);
  image.height = read_int(in);
  int layers = read_int(in);
  image.format = read_int(in);
  uint64_t usage;
  int64_t reserved;
  if (AParcel_readUint64(in, &usage) || AParcel_readInt64(in, &reserved))
    return STATUS_BAD_VALUE;
  image.usage = usage;
  bool valid = image.valid() && layers == 1 && !reserved && read_int(in) == 0;
  printf("Gralloc %dx%d format=%d usage=%lx valid=%d\n", image.width, image.height,
         image.format, image.usage, valid);
  if (code == IsSupported) return AParcel_writeBool(out, valid);
  if (!valid || AParcel_setDataPosition(in, start+size) || read_int(in) != 1)
    return STATUS_BAD_VALUE;
  int fd = image.gpu() ? allocate_gpu(image) : allocate_cpu(image);
  if (fd < 0) return STATUS_NO_MEMORY;
  static int id;
  image.id = ++id;
  image.set_plane();
  // AllocationResult {stride, NativeHandle[] {ParcelFileDescriptor[], int[]}}
  AParcel_writeInt32(out, 1);
  int outer = AParcel_getDataPosition(out);
  AParcel_writeInt32(out, 0);
  AParcel_writeInt32(out, image.width);
  AParcel_writeInt32(out, 1);
  AParcel_writeInt32(out, 1);
  int handle = AParcel_getDataPosition(out);
  AParcel_writeInt32(out, 0);
  AParcel_writeInt32(out, 1);
  auto status = AParcel_writeParcelFileDescriptor(out, fd);
  close(fd);
  if (status) return status;
  int32_t data[Layout::Words];
  memcpy(data, &image, sizeof image);
  AParcel_writeInt32Array(out, data, Layout::Words);
  int end = AParcel_getDataPosition(out);
  AParcel_setDataPosition(out, handle);
  AParcel_writeInt32(out, end-handle);
  AParcel_setDataPosition(out, outer);
  AParcel_writeInt32(out, end-outer);
  return AParcel_setDataPosition(out, end);
}

}

int main()
{
  int fd = start_polling();
  auto allocator = AIBinder_new(interface(Allocator, allocate), nullptr);
  AIBinder_markVintfStability(allocator);
  require(AServiceManager_addService(allocator, Instance) == EX_NONE, "register allocator");
  puts("Gralloc registered");
  for (;;) dispatch_one(fd);
}
