#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

struct dma_heap_allocation_data {
    uint64_t len;
    uint32_t fd;
    uint32_t fd_flags;
    uint64_t heap_flags;
};

#define DMA_HEAP_IOC_MAGIC 'H'
#define DMA_HEAP_IOCTL_ALLOC _IOWR(DMA_HEAP_IOC_MAGIC, 0x0, struct dma_heap_allocation_data)

struct ion_heap_data {
    char name[32];
    uint32_t type;
    uint32_t heap_id;
    uint32_t reserved0;
    uint32_t reserved1;
    uint32_t reserved2;
};

int ion_open(void) {
    return open("/dev/dma_heap/system", O_RDONLY | O_CLOEXEC);
}

int ion_close(int fd) {
    return fd >= 0 ? close(fd) : 0;
}

int ion_is_legacy(int fd) {
    (void)fd;
    return 0;
}

int ion_is_using_modular_heaps(int fd) {
    (void)fd;
    return 0;
}

int ion_query_heap_cnt(int fd, int *cnt) {
    (void)fd;
    if (cnt) *cnt = 1;
    return 0;
}

int ion_query_get_heaps(int fd, int cnt, void *buffers) {
    (void)fd;
    if (cnt >= 1 && buffers) {
        struct ion_heap_data *h = (struct ion_heap_data *)buffers;
        memset(h, 0, sizeof(*h));
        strcpy(h->name, "qsecom");
        h->type = 0;
        h->heap_id = 0;
    }
    return 0;
}

int ion_alloc_fd(int fd, size_t len, size_t align, unsigned int heap_mask,
                 unsigned int flags, int *handle_fd) {
    (void)align; (void)heap_mask; (void)flags;
    if (!handle_fd) return -EINVAL;
    int heap_fd = fd;
    int opened = 0;
    if (heap_fd < 0) {
        heap_fd = open("/dev/dma_heap/system", O_RDONLY | O_CLOEXEC);
        if (heap_fd < 0) return -errno;
        opened = 1;
    }
    struct dma_heap_allocation_data data = {
        .len = (len + 4095) & ~(size_t)4095,
        .fd = 0,
        .fd_flags = O_RDWR | O_CLOEXEC,
        .heap_flags = 0,
    };
    if (data.len == 0) data.len = 4096;
    int ret = ioctl(heap_fd, DMA_HEAP_IOCTL_ALLOC, &data);
    int saved_err = errno;
    if (opened) close(heap_fd);
    if (ret < 0) return -saved_err;
    *handle_fd = (int)data.fd;
    return 0;
}

int ion_alloc(int fd, size_t len, size_t align, unsigned int heap_mask,
              unsigned int flags, int *handle) {
    return ion_alloc_fd(fd, len, align, heap_mask, flags, handle);
}

int ion_free(int fd, int handle) {
    (void)fd;
    return handle >= 0 ? close(handle) : 0;
}

int ion_share(int fd, int handle, int *share_fd) {
    (void)fd;
    if (!share_fd) return -EINVAL;
    *share_fd = dup(handle);
    return *share_fd < 0 ? -errno : 0;
}

int ion_import(int fd, int share_fd, int *handle) {
    (void)fd;
    if (!handle) return -EINVAL;
    *handle = dup(share_fd);
    return *handle < 0 ? -errno : 0;
}

int ion_map(int fd, int handle, size_t length, int prot, int flags, off_t offset,
            unsigned char **ptr, int *map_fd) {
    (void)fd;
    void *p = mmap(NULL, length, prot, flags, handle, offset);
    if (p == MAP_FAILED) return -errno;
    if (ptr) *ptr = (unsigned char *)p;
    if (map_fd) *map_fd = dup(handle);
    return 0;
}

int ion_sync_fd(int fd, int handle_fd) {
    (void)fd; (void)handle_fd;
    return 0;
}
