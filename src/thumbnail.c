#include "thumbnail.h"

#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#define STBI_NO_HDR
#define STBI_NO_LINEAR
#define STBI_MAX_DIMENSIONS 16384
#define STB_IMAGE_IMPLEMENTATION
#include "stb_image.h"
#define STB_IMAGE_RESIZE_IMPLEMENTATION
#include "stb_image_resize2.h"
#include <webp/decode.h>

Thumbnail thumbnail_read(const char *path, uint64_t max_bytes)
{
    Thumbnail out = {0};
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) return out;
    struct stat st;
    if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size <= 0 ||
        (uint64_t)st.st_size > max_bytes || st.st_size > G_MAXINT) {
        close(fd);
        return out;
    }
    int size = st.st_size, received = 0;
    unsigned char *data = g_malloc(size);
    while (received < size) {
        ssize_t n = read(fd, data + received, size - received);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        received += n;
    }
    close(fd);
    int w, h, channels;
    gboolean webp = WebPGetInfo(data, received, &w, &h);
    if ((webp || stbi_info_from_memory(data, received, &w, &h, &channels)) &&
        w > 0 && h > 0 && (uint64_t)w * h <= 32000000) {
        unsigned char *rgba = webp ? WebPDecodeRGBA(data, received, &w, &h) :
                                     stbi_load_from_memory(data, received, &w, &h, &channels, 4);
        if (rgba) {
            double scale = MIN(1.0, 300.0 / MAX(w, h));
            out.width = MAX(1, (int)(scale * w + 0.5));
            out.height = MAX(1, (int)(scale * h + 0.5));
            out.pixels = g_malloc_n(out.width * out.height, 4);
            if (!stbir_resize_uint8_srgb(rgba, w, h, w * 4, out.pixels,
                                        out.width, out.height, out.width * 4, STBIR_RGBA))
                g_clear_pointer(&out.pixels, g_free);
            if (webp) WebPFree(rgba);
            else stbi_image_free(rgba);
        }
    }
    g_free(data);
    return out;
}
