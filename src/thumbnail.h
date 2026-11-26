#ifndef DIRLANE_THUMBNAIL_H
#define DIRLANE_THUMBNAIL_H
#include "dirlane.h"

typedef struct {
    unsigned char *pixels;
    int width, height;
} Thumbnail;

Thumbnail thumbnail_read(const char *, uint64_t);
#endif
