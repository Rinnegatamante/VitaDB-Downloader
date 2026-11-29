/*
 * This file is part of VitaDB Downloader
 * Copyright 2025 Rinnegatamante
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published
 * by the Free Software Foundation, version 3 of the License, or (at your
 * option) any later version.
 *
 * This program is distributed in the hope that it will be useful, but
 * WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU
 * General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program. If not, see <http://www.gnu.org/licenses/>.
 */

#ifndef _PLAYER_H
#define _PLAYER_H

void video_open(const char *path);
GLuint video_get_frame(int *width, int *height);
void video_close();
uint64_t video_get_current_time();
uint64_t video_get_total_time();
bool video_is_finished();
void video_open_background(const char *path);
void video_close_background();
void video_suspend_background();
void video_resume_background(const char *path);
GLuint video_get_background_frame(float *u, float *v);

#endif
