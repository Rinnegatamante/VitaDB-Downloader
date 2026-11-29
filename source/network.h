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

#ifndef _NETWORK_H
#define _NETWORK_H

#include <string>
#include <vector>

#define MEM_BUFFER_SIZE (32 * 1024 * 1024)
#define VIDEO_DECODER_BUFFER_SIZE (MEM_BUFFER_SIZE / 8)

#define TEMP_DOWNLOAD_NAME "ux0:data/VitaDB/temp.tmp"

extern uint8_t *generic_mem_buffer;
extern volatile uint64_t total_bytes;
extern volatile uint64_t downloaded_bytes;
extern volatile uint8_t downloader_pass;

bool init_network();
void lock_foreground_network();
void unlock_foreground_network();
void queue_app_icons(const std::vector<std::string> &icons);
bool app_icon_is_missing(const char *name);
bool get_app_icon_download_progress(unsigned &downloaded, unsigned &total);
void stop_app_icon_downloads();

int appListThread(unsigned int args, void *arg);
int appPspListThread(unsigned int args, void *arg);
int downloadThread(unsigned int args, void *arg);

bool download_file(char *url, char *text, bool cancelable = false, int custom_index = -1, int custom_num_passes = -1, GLuint bg_tex = 0);
void silent_download(char *url);
void early_download_file(char *url, char *text);
bool stream_video(const char *url);

#endif
