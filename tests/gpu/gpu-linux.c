// Exercise VirGL vertex buffers through the standard virtio-gpu DRM ABI.
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <string.h>
#include <stdio.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <drm/virtgpu_drm.h>

#define CHECK(test) do { if (!(test)) { perror(#test); return __LINE__; } } while (0)

enum { MiB = 1024 * 1024, Bytes = 8 * MiB, Count = 33 };

static int create(int fd, unsigned size, struct drm_virtgpu_resource_create *bo)
{
    *bo = (struct drm_virtgpu_resource_create){
        .target = 0, .format = 64, .bind = 1 << 4, // BUFFER, R8_UNORM, VERTEX_BUFFER
        .width = size, .height = 1, .depth = 1, .array_size = 1, .size = size
    };
    return ioctl(fd, DRM_IOCTL_VIRTGPU_RESOURCE_CREATE, bo);
}

static int allocate(int fd, unsigned size, struct drm_virtgpu_resource_create *bo, unsigned char **data)
{
    CHECK(!create(fd, size, bo));
    struct drm_virtgpu_map map = {.handle = bo->bo_handle};
    CHECK(!ioctl(fd, DRM_IOCTL_VIRTGPU_MAP, &map));
    *data = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, map.offset);
    CHECK(*data != MAP_FAILED);
    CHECK(!(*data)[0] && !(*data)[size - 1]);
    return 0;
}

// The driver's grant is shared by all runs. Leave every remaining GEM
// handle and the DRM fd open when the guest is killed.
static int exhaust(int fd)
{
    struct drm_virtgpu_resource_create bo;
    unsigned first = 0;
    unsigned count = 0;
    while (!create(fd, 32 * MiB, &bo)) {
        if (!count) first = bo.bo_handle;
        ++count;
        CHECK(count <= 11);
    }
    CHECK(errno == ENOMEM && count >= 8);
    struct drm_gem_close drop = {.handle = first};
    CHECK(!ioctl(fd, DRM_IOCTL_GEM_CLOSE, &drop));
    CHECK(!create(fd, 32 * MiB, &bo));
    printf("GPU quota reached after %u buffers, replacement succeeded\n", count);
    fflush(stdout);
    kill(getpid(), SIGKILL);
    return 1;
}

int main(int argc, char **argv)
{
    int fd = open("/dev/dri/renderD128", O_RDWR);
    CHECK(fd >= 0);
    if (argc == 2 && !strcmp(argv[1], "exhaust")) return exhaust(fd);
    // A full-size first allocation cannot share the command area.
    struct drm_virtgpu_resource_create full;
    unsigned char *pages;
    CHECK(!allocate(fd, 32 * MiB, &full, &pages));
    struct drm_gem_close first = {.handle = full.bo_handle};
    CHECK(!ioctl(fd, DRM_IOCTL_GEM_CLOSE, &first));
    CHECK(!munmap(pages, 32 * MiB));

    for (int round = 1; round <= 2; ++round) {
        struct drm_virtgpu_resource_create bo[Count];
        unsigned char *data[Count];
        for (unsigned i = 0; i < Count; ++i) {
            CHECK(!allocate(fd, Bytes, &bo[i], &data[i]));
            data[i][0] = round;
            data[i][Bytes - 1] = i + 1;
            struct drm_virtgpu_3d_transfer_to_host upload = {
                .bo_handle = bo[i].bo_handle, .box = {.w = Bytes, .h = 1, .d = 1}
            };
            CHECK(!ioctl(fd, DRM_IOCTL_VIRTGPU_TRANSFER_TO_HOST, &upload));
            data[i][Bytes - 1] = 0;
        }
        for (unsigned i = 0; i < Count; ++i) {
            struct drm_virtgpu_3d_transfer_from_host download = {
                .bo_handle = bo[i].bo_handle, .box = {.w = Bytes, .h = 1, .d = 1}
            };
            CHECK(!ioctl(fd, DRM_IOCTL_VIRTGPU_TRANSFER_FROM_HOST, &download));
            struct drm_gem_close close_bo = {.handle = bo[i].bo_handle};
            CHECK(!ioctl(fd, DRM_IOCTL_GEM_CLOSE, &close_bo));
        }
        // mmap references still own all the pages after GEM_CLOSE.
        struct drm_virtgpu_resource_create extra;
        unsigned char *probe;
        CHECK(!allocate(fd, Bytes, &extra, &probe));
        for (unsigned i = 0; i < Count; ++i) {
            CHECK(data[i][0] == round && data[i][Bytes - 1] == i + 1);
            CHECK(!munmap(data[i], Bytes));
        }
        CHECK(!munmap(probe, Bytes));
        struct drm_gem_close drop = {.handle = extra.bo_handle};
        CHECK(!ioctl(fd, DRM_IOCTL_GEM_CLOSE, &drop));
    }
    CHECK(!close(fd));
    puts("PASS: multi-pool VirGL transfer and GEM mapping lifetime");
    return 0;
}
