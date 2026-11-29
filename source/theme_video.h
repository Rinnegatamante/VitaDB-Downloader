#ifndef _THEME_VIDEO_H
#define _THEME_VIDEO_H

#include <vitaGL.h>

bool theme_video_open(const char *path);
void theme_video_close();
bool theme_video_active();
GLuint theme_video_get_frame(float *u, float *v);

void *video_alloc_aligned_vram(uint32_t size, uint32_t alignment);
void video_free_aligned_vram(void *ptr);

#endif
