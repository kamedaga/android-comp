#include "layout.h"
#include "IMapper.h"
#include <cstring>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

namespace {
constexpr char Standard[] = "android.hardware.graphics.common.StandardMetadataType";
struct Imported {
  NATIVE_HANDLE_DECLARE_STORAGE(storage, 1, Layout::Words);
  Layout image;
  void *pixels;
  bool locked;
};

Imported &get(buffer_handle_t handle)
{
  return *reinterpret_cast<Imported *>(const_cast<native_handle_t *>(handle));
}

AIMapper_Error acquire(const native_handle_t *raw, buffer_handle_t *out)
{
  if (raw->version != sizeof(native_handle_t) || raw->numFds != 1 || raw->numInts != Layout::Words)
    return AIMAPPER_ERROR_BAD_BUFFER;
  Layout image;
  memcpy(&image, raw->data+1, sizeof image);
  struct stat st;
  if (!image.valid_plane() || fstat(raw->data[0], &st) || st.st_size != off_t(image.bytes()))
    return AIMAPPER_ERROR_BAD_BUFFER;

  // BinderのParcelが破棄された後も、このTaskのfdで写像を維持する。
  int fd = dup(raw->data[0]);
  if (fd < 0) return AIMAPPER_ERROR_NO_RESOURCES;
  void *pixels = image.gpu() ? nullptr : mmap(nullptr, image.bytes(), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  if (pixels == MAP_FAILED) {
    close(fd);
    return AIMAPPER_ERROR_NO_RESOURCES;
  }
  auto *item = new Imported{{}, image, pixels, false};
  auto *h = reinterpret_cast<native_handle_t *>(item->storage);
  memcpy(h, raw, sizeof item->storage);
  h->data[0] = fd;
  *out = h;
  return AIMAPPER_ERROR_NONE;
}

AIMapper_Error release(buffer_handle_t h)
{
  auto &item = get(h);
  if (item.pixels) munmap(item.pixels, item.image.bytes());
  close(h->data[0]);
  delete &item;
  return AIMAPPER_ERROR_NONE;
}

AIMapper_Error lock(buffer_handle_t h, uint64_t usage, ARect r, int fence, void **data)
{
  auto &item = get(h);
  if (fence >= 0) { close(fence); return AIMAPPER_ERROR_UNSUPPORTED; }
  if (item.image.gpu()) return AIMAPPER_ERROR_UNSUPPORTED;
  if (item.locked || !(usage & 0x33) || (usage & ~item.image.usage & 0x33) ||
      r.left < 0 || r.top < 0 || r.right < r.left || r.bottom < r.top ||
      r.right > item.image.width || r.bottom > item.image.height)
    return AIMAPPER_ERROR_BAD_VALUE;
  item.locked = true;
  *data = item.pixels;
  return AIMAPPER_ERROR_NONE;
}

int32_t metadata(buffer_handle_t h, int64_t type, void *dest, size_t capacity)
{
  auto &img = get(h).image;
  // AOSPのMetadataWriterと同じく、文字列長と型は64 bitで詰める。
  size_t size = 0;
  auto write = [&](const void *p, size_t n) {
    if (dest && size + n <= capacity) memcpy(static_cast<char *>(dest)+size, p, n);
    size += n;
  };
  auto number = [&](int64_t v) { write(&v, 8); };
  auto word = [&](uint32_t v) { write(&v, 4); };
  auto name = [&](const char *s) { number(strlen(s)); write(s, strlen(s)); };
  name(Standard);
  number(type);
  switch (type) {
    case 1: number(img.id); break;
    case 3: number(img.width); break;
    case 4: number(img.height); break;
    case 5: number(1); break;
    case 6: word(img.format); break;
    case 7: word(img.fourcc); break;
    case 8: case 11: number(0); break;
    case 9: number(img.usage); break;
    case 10: number(img.bytes()); break;
    case 15: { // PLANE_LAYOUTS。RGBXの末尾8ビットは成分に含めない。
      number(1);
      int count = img.format == Layout::Rgbx8888 ? 3 : 4;
      number(count);
      constexpr int64_t channels[] = {1<<10, 1<<11, 1<<12, 1<<30};
      for (int i = 0; i < count; ++i) {
        name("android.hardware.graphics.common.PlaneLayoutComponentType");
        number(channels[i]);
        number(i*8);
        number(8);
      }
      number(0); number(32); number(img.width*4);
      number(img.width); number(img.height); number(img.bytes());
      number(1); number(1);
      break;
    }
    case 23: word(img.width); break;
    default: return -AIMAPPER_ERROR_UNSUPPORTED;
  }
  return size;
}
}

extern "C" AIMapper_Error AIMapper_loadIMapper(AIMapper **out)
{
  static AIMapper mapper = [] {
    AIMapper mapper{};
    mapper.version = AIMAPPER_VERSION_5;
    auto &v = mapper.v5;
    v.importBuffer = acquire;
    v.freeBuffer = release;
    v.lock = lock;
    v.unlock = [](buffer_handle_t h, int *fence) {
      if (!get(h).locked) return AIMAPPER_ERROR_BAD_VALUE;
      get(h).locked = false;
      *fence = -1;
      return AIMAPPER_ERROR_NONE;
    };
    // 共有写像を直接読み書きするので、別のCPUキャッシュへの転送は不要。
    v.flushLockedBuffer = v.rereadLockedBuffer = [](buffer_handle_t h) {
      return get(h).locked ? AIMAPPER_ERROR_NONE : AIMAPPER_ERROR_BAD_VALUE;
    };
    v.getTransportSize = [](buffer_handle_t, uint32_t *fds, uint32_t *ints) {
      *fds = 1;
      *ints = Layout::Words;
      return AIMAPPER_ERROR_NONE;
    };
    v.getStandardMetadata = metadata;
    v.getMetadata = [](buffer_handle_t h, AIMapper_MetadataType type, void *p, size_t n) {
      return strcmp(type.name, Standard) ? -AIMAPPER_ERROR_UNSUPPORTED : metadata(h,type.value,p,n);
    };
    v.setStandardMetadata = [](buffer_handle_t, int64_t, const void *, size_t) { return AIMAPPER_ERROR_UNSUPPORTED; };
    v.setMetadata = [](buffer_handle_t, AIMapper_MetadataType, const void *, size_t) { return AIMAPPER_ERROR_UNSUPPORTED; };
    v.listSupportedMetadataTypes = [](const AIMapper_MetadataTypeDescription **list, size_t *count) {
      *list = nullptr;
      *count = 0;
      return AIMAPPER_ERROR_UNSUPPORTED;
    };
    v.dumpBuffer = [](buffer_handle_t, AIMapper_DumpBufferCallback, void *) { return AIMAPPER_ERROR_UNSUPPORTED; };
    v.dumpAllBuffers = [](AIMapper_BeginDumpBufferCallback, AIMapper_DumpBufferCallback, void *) {
      return AIMAPPER_ERROR_UNSUPPORTED;
    };
    v.getReservedRegion = [](buffer_handle_t, void **addr, uint64_t *size) {
      *addr = nullptr;
      *size = 0;
      return AIMAPPER_ERROR_UNSUPPORTED;
    };
    return mapper;
  }();
  *out = &mapper;
  return AIMAPPER_ERROR_NONE;
}
