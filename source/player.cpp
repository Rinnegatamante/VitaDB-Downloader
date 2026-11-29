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

#include <vitasdk.h>
#include <vitaGL.h>
#include <stdio.h>
#include <malloc.h>
#include <string.h>
#include <atomic>

#include "network.h"
#include "theme_video.h"

#define VIDEO_BUFFERS_NUM (5)
#define FB_ALIGNMENT 0x40000
#define ALIGN_MEM(x, align) (((x) + ((align) - 1)) & ~((align) - 1))

extern "C" {
#define SCE_AVPLAYER_STATE_READY (2)
int sceAvPlayerStreamCount(SceAvPlayerHandle handle);
int sceAvPlayerEnableStream(SceAvPlayerHandle handle, uint32_t stream_idx);
};

//#define DEBUG_PLAYER // Uncomment this to enable video player debugging

extern volatile int video_decoder_idx;
extern volatile bool is_canceled;

enum {
	PLAYER_INACTIVE,
	PLAYER_ACTIVE,
	PLAYER_STOP,
};

enum {
	PLAYER_UNPAUSED,
	PLAYER_PAUSED
};

SceAvPlayerHandle movie_player;

static int player_state = PLAYER_INACTIVE;
static int player_pause_state = PLAYER_UNPAUSED;

GLuint movie_frame[VIDEO_BUFFERS_NUM];
uint8_t movie_frame_idx = 0;
SceGxmTexture *movie_tex[VIDEO_BUFFERS_NUM];
bool first_frame = true;
uint64_t video_len = 0;

static bool finished = false;
static std::atomic<bool> trailer_closing{false};
static std::atomic<bool> trailer_failed{false};
static int audio_port = -1;
static SceUID audio_thid;
SceUID video_stream_thid = -1;

static bool is_local = true;
static bool background_uses_avplayer = false;
static bool background_suspended = false;

void *mem_alloc(void *p, uint32_t align, uint32_t size) {
	return memalign(align, size);
}

void mem_free(void *p, void *ptr) {
	free(ptr);
}

void *gpu_alloc(void *p, uint32_t align, uint32_t size) {
	if (align < FB_ALIGNMENT) {
		align = FB_ALIGNMENT;
	}
	size = ALIGN_MEM(size, align);
	// Leave contiguous main memory available for AvPlayer's unmap block.
	if (theme_video_active() && align < 0x100000) {
		if (void *output = video_alloc_aligned_vram(size, align))
			return output;
	}
	return vglAlloc(size, VGL_MEM_PHYCONT);
}

void gpu_free(void *p, void *ptr) {
	glFinish();
	SceKernelMemBlockInfo block = {};
	block.size = sizeof(block);
	if (ptr && sceKernelGetMemBlockInfoByAddr(ptr, &block) >= 0 &&
	    block.type == SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW)
		video_free_aligned_vram(ptr);
	else
		vglFree(ptr);
}

void video_events_handle(void* jumpback, int32_t event_type, int32_t src, void *data) {
	if (event_type == SCE_AVPLAYER_STATE_READY && !trailer_closing.load()) {
		const int streams_num = sceAvPlayerStreamCount(movie_player);
		bool video_enabled = false;
		for (int i = 0; i < streams_num; i++) {
			SceAvPlayerStreamInfo stream_info;
			if (sceAvPlayerGetStreamInfo(movie_player, i, &stream_info) < 0)
				continue;
			if (stream_info.type == SCE_AVPLAYER_VIDEO && sceAvPlayerEnableStream(movie_player, i) >= 0) {
				video_len = stream_info.duration;
				video_enabled = true;
			} else if (stream_info.type == SCE_AVPLAYER_AUDIO) {
				sceAvPlayerEnableStream(movie_player, i);
			}
		}
		if (!video_enabled || sceAvPlayerStart(movie_player) < 0)
			trailer_failed.store(true);
	}
}

int video_audio_thread(SceSize args, void *argp) {
	SceAvPlayerFrameInfo frame;
	sceClibMemset(&frame, 0, sizeof(SceAvPlayerFrameInfo));

	while (!trailer_closing.load()) {
		if (sceAvPlayerIsActive(movie_player) && sceAvPlayerGetAudioData(movie_player, &frame)) {
			sceAudioOutSetConfig(audio_port, 1024, frame.details.audio.sampleRate, frame.details.audio.channelCount == 1 ? SCE_AUDIO_OUT_MODE_MONO : SCE_AUDIO_OUT_MODE_STEREO);
			sceAudioOutOutput(audio_port, frame.pData);
		} else {
			sceKernelDelayThread(1000);
		}
	}

	return 0;
}

void video_audio_init(void) {
	audio_port = sceAudioOutOpenPort(SCE_AUDIO_OUT_PORT_TYPE_VOICE, 1024, 44100, SCE_AUDIO_OUT_MODE_STEREO);
}

void video_audio_shutdown(void) {
	if (audio_port >= 0) {
		sceAudioOutReleasePort(audio_port);
		audio_port = -1;
	}
}

int video_stream_start(void *argp, const char *url) {
	return 0;
}

int video_stream_stop(void *argp) {
	return 0;
}

int video_stream_read(void *argp, uint8_t *buffer, uint64_t pos, uint32_t len) {
#ifdef DEBUG_PLAYER
	sceClibPrintf("player.cpp: Called video_stream_read with pos: 0x%llX size: %u\n", pos, len);
#endif

	if (len > VIDEO_DECODER_BUFFER_SIZE) {
		return 0;
	}
	
	// Wait until downloader catches up with the decoder
	while (pos + len > downloaded_bytes && !is_canceled) {
		// If we reached end of video, we just throw at the decoder last bytes left
		if (downloaded_bytes == total_bytes) {
			len = pos < downloaded_bytes ? downloaded_bytes - pos : 0;
			break;
		}

#ifdef DEBUG_PLAYER
		sceClibPrintf("player:cpp video_stream_read pos: 0x%llX size: %u with total: %llX/%llX\n", pos, len, downloaded_bytes, total_bytes);
#endif		
		sceKernelDelayThread(1000);
	}
	if (is_canceled || !len)
		return 0;
	
	// Properly transfering downloaded data to decoder (FIXME: sceClibMemcpy here causes some random Prefetch Abort exceptions raising)
	int buffer_id = ((pos + len) / VIDEO_DECODER_BUFFER_SIZE) % 2;
	uint64_t normalized_pos = pos % VIDEO_DECODER_BUFFER_SIZE;
	if (buffer_id != video_decoder_idx) { // Buffer fulled, buffer swap required
		memcpy(buffer, &generic_mem_buffer[video_decoder_idx * VIDEO_DECODER_BUFFER_SIZE + normalized_pos], VIDEO_DECODER_BUFFER_SIZE - normalized_pos);
		video_decoder_idx = (video_decoder_idx + 1) % 2;
		memcpy(buffer + VIDEO_DECODER_BUFFER_SIZE - normalized_pos, &generic_mem_buffer[video_decoder_idx * VIDEO_DECODER_BUFFER_SIZE], len - (VIDEO_DECODER_BUFFER_SIZE - normalized_pos));
	} else
		memcpy(buffer, &generic_mem_buffer[video_decoder_idx * VIDEO_DECODER_BUFFER_SIZE + normalized_pos], len);
	
	return len;
}

uint64_t video_stream_size(void *argp) {
	// Wait until the downloader properly parsed response header for real video file size
	while (total_bytes == 0xFFFFFFFF && !is_canceled) {
		sceKernelDelayThread(1000);
	}

	return is_canceled ? 0 : total_bytes;
}

static void join_video_download() {
	if (video_stream_thid >= 0) {
		sceKernelWaitThreadEnd(video_stream_thid, NULL, NULL);
		sceKernelDeleteThread(video_stream_thid);
		video_stream_thid = -1;
	}
}

void video_close() {
	if (player_state == PLAYER_ACTIVE) {
		if (!is_local) {
			trailer_closing.store(true);
			is_canceled = true;
			if (audio_thid >= 0) {
				sceKernelWaitThreadEnd(audio_thid, NULL, NULL);
				sceKernelDeleteThread(audio_thid);
			}
			video_audio_shutdown();
		}
		sceAvPlayerStop(movie_player);
		sceAvPlayerClose(movie_player);
		if (!is_local)
			join_video_download();
		player_state = PLAYER_INACTIVE;
		glDeleteTextures(VIDEO_BUFFERS_NUM, movie_frame);
	}
}

void video_open(const char *path) {
	finished = false;
	trailer_closing.store(false);
	trailer_failed.store(false);
	video_len = 0;
	first_frame = true;
	glGenTextures(VIDEO_BUFFERS_NUM, movie_frame);
	for (int i = 0; i < VIDEO_BUFFERS_NUM; i++) {
		glBindTexture(GL_TEXTURE_2D, movie_frame[i]);
		glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 8, 8, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
		movie_tex[i] = vglGetGxmTexture(GL_TEXTURE_2D);
	}
	
	// Check if the supplied path is a remote video
	is_local = strncmp(path, "http", 4);
	if (!is_local && !stream_video(path)) {
		trailer_failed.store(true);
		glDeleteTextures(VIDEO_BUFFERS_NUM, movie_frame);
		return;
	}
	
	SceAvPlayerInitData playerInit;
	memset(&playerInit, 0, sizeof(SceAvPlayerInitData));

	playerInit.memoryReplacement.allocate = mem_alloc;
	playerInit.memoryReplacement.deallocate = mem_free;
	playerInit.memoryReplacement.allocateTexture = gpu_alloc;
	playerInit.memoryReplacement.deallocateTexture = gpu_free;

	playerInit.basePriority = 0xA0;
	playerInit.numOutputVideoFrameBuffers = VIDEO_BUFFERS_NUM;
#if 0
	playerInit.debugLevel = 3;
#endif

	// Set callbacks for video streaming
	if (!is_local) {
		playerInit.fileReplacement.objectPointer = NULL;
		playerInit.fileReplacement.open = video_stream_start;
		playerInit.fileReplacement.close = video_stream_stop;
		playerInit.fileReplacement.readOffset = video_stream_read;
		playerInit.fileReplacement.size = video_stream_size;
		playerInit.eventReplacement.eventCallback = video_events_handle;
		
	} else {
		playerInit.autoStart = GL_TRUE;
	}

	movie_player = sceAvPlayerInit(&playerInit);
	// Successful handles are pointers in the user address range.
	const bool valid = movie_player && movie_player != -1 && (static_cast<uint32_t>(movie_player) >> 24) != 0x80;
	if (!valid || sceAvPlayerAddSource(movie_player, is_local ? path : "remote_stream.mp4") < 0) {
		trailer_closing.store(true);
		if (!is_local)
			is_canceled = true;
		if (valid)
			sceAvPlayerClose(movie_player);
		join_video_download();
		glDeleteTextures(VIDEO_BUFFERS_NUM, movie_frame);
		trailer_failed.store(true);
		return;
	}

	if (is_local) {
		sceAvPlayerSetLooping(movie_player, 1);
	} else {
		video_audio_init();
		audio_thid = -1;
		if (audio_port >= 0) {
			audio_thid = sceKernelCreateThread("video_audio_thread", video_audio_thread, 0x10000100 - 10, 0x4000, 0, 0, NULL);
			if (audio_thid >= 0 && sceKernelStartThread(audio_thid, 0, NULL) < 0) {
				sceKernelDeleteThread(audio_thid);
				audio_thid = -1;
			}
		}
	}
	
	player_state = PLAYER_ACTIVE;
}

GLuint video_get_frame(int *width, int *height) {
	if (player_state == PLAYER_ACTIVE) {
		if (sceAvPlayerIsActive(movie_player)) {
			SceAvPlayerFrameInfo frame;
			if (sceAvPlayerGetVideoData(movie_player, &frame)) {
				movie_frame_idx = (movie_frame_idx + 1) % VIDEO_BUFFERS_NUM;
				sceGxmTextureInitLinear(
					movie_tex[movie_frame_idx],
					frame.pData,
					SCE_GXM_TEXTURE_FORMAT_YVU420P2_CSC1,
					frame.details.video.width,
					frame.details.video.height, 0);
				*width = frame.details.video.width;
				*height = frame.details.video.height;
				sceGxmTextureSetMinFilter(movie_tex[movie_frame_idx], SCE_GXM_TEXTURE_FILTER_LINEAR);
				sceGxmTextureSetMagFilter(movie_tex[movie_frame_idx], SCE_GXM_TEXTURE_FILTER_LINEAR);
				first_frame = false;
			}
			return first_frame ? 0xDEADBEEF : movie_frame[movie_frame_idx];
		} else if (!first_frame) {
			finished = true;
		}
	}
	
	return 0xDEADBEEF;
}

uint64_t video_get_current_time() {
	if (player_state == PLAYER_ACTIVE && sceAvPlayerIsActive(movie_player)) {
		return sceAvPlayerCurrentTime(movie_player);
	}
	return 0;
}

uint64_t video_get_total_time() {
	return video_len;
}

bool video_is_finished() {
	return finished || trailer_failed.load();
}

void video_open_background(const char *path) {
	if (theme_video_active() || background_uses_avplayer)
		return;
	background_uses_avplayer = !theme_video_open(path);
	if (background_uses_avplayer)
		video_open(path);
}

void video_close_background() {
	if (background_uses_avplayer) {
		if (!background_suspended)
			video_close();
		background_uses_avplayer = false;
		background_suspended = false;
	} else {
		theme_video_close();
	}
}

void video_suspend_background() {
	if (background_uses_avplayer && !background_suspended) {
		background_suspended = true;
		video_close();
	}
}

void video_resume_background(const char *path) {
	if (background_suspended) {
		background_suspended = false;
		video_open(path);
	}
}

GLuint video_get_background_frame(float *u, float *v) {
	if (background_uses_avplayer) {
		int width, height;
		return background_suspended ? 0xDEADBEEF : video_get_frame(&width, &height);
	}
	return theme_video_active() ? theme_video_get_frame(u, v) : 0xDEADBEEF;
}
