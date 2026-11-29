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
 
#include <iostream>
#include <string>
#include <locale>
#include <atomic>
#include <deque>
#include <curl/curl.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <vitasdk.h>
#include <vitaGL.h>
#include "dialogs.h"
#include "network.h"
#include "robin_hood.h"
#include "stb_image.h"

//#define DEBUG_NET // Uncomment this to enable downloader debugging

volatile char generic_url[512];
static CURL *curl_handle = NULL;
volatile uint64_t total_bytes = 0xFFFFFFFF;
volatile uint64_t downloaded_bytes = 0;
volatile uint8_t downloader_pass = 1;
static volatile bool package_download_done = false;
static volatile bool package_download_failed = false;
volatile bool is_cancelable = false;
volatile bool is_canceled = false;
uint8_t *generic_mem_buffer = nullptr;
static SceUID fh;
char *bytes_string;
extern int SCE_CTRL_CANCEL;
extern SceUID video_stream_thid;

volatile uint64_t video_buffer_bytes = 0;
volatile int video_decoder_idx = 0;
volatile int video_downloader_idx = 0;

static SceUID network_mutex = -1;
static std::atomic<unsigned> foreground_requests(0);

bool init_network() {
	network_mutex = sceKernelCreateMutex("VitaDB Network", 0, 0, nullptr);
	return network_mutex >= 0 && curl_global_init(CURL_GLOBAL_DEFAULT) == CURLE_OK;
}

void lock_foreground_network() {
	foreground_requests.fetch_add(1);
	sceKernelLockMutex(network_mutex, 1, nullptr);
}

void unlock_foreground_network() {
	sceKernelUnlockMutex(network_mutex, 1);
	foreground_requests.fetch_sub(1);
}

static SceUID icon_mutex = -1;
static SceUID icon_work = -1;
static std::deque<std::string> icon_queue;
static robin_hood::unordered_flat_set<std::string> missing_app_icons;
static unsigned icon_downloaded = 0;
static unsigned icon_total = 0;
static unsigned icon_pending = 0;
static bool icon_worker_failed = false;
static std::atomic<bool> icon_stop(false);
static SceUID icon_thread = -1;

static size_t write_icon(void *data, size_t size, size_t count, void *arg) {
	const size_t limit = 4 * 1024 * 1024;
	auto &bytes = *static_cast<std::vector<uint8_t> *>(arg);
	if (size && count > (limit - bytes.size()) / size) {
		return 0;
	}
	size_t length = size * count;
	const uint8_t *begin = static_cast<const uint8_t *>(data);
	bytes.insert(bytes.end(), begin, begin + length);
	return length;
}

static int icon_progress(void *, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
	return icon_stop.load() || foreground_requests.load() != 0;
}

enum class IconDownloadResult { Failed, Complete, Deferred };

static IconDownloadResult download_app_icon(CURL *curl, const std::string &name) {
	char dir[64], path[256];
	snprintf(dir, sizeof(dir), "ux0:data/VitaDB/icons/%c%c", name[0], name[1]);
	snprintf(path, sizeof(path), "%s/%s", dir, name.c_str());
	SceIoStat stat;
	if (sceIoGetstat(path, &stat) < 0 || stat.st_size == 0) {
		std::vector<uint8_t> bytes;
		std::string url = "https://www.rinnegatamante.eu/vitadb/icons/" + name;
		curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
		curl_easy_setopt(curl, CURLOPT_WRITEDATA, &bytes);
		CURLcode result = curl_easy_perform(curl);
		if (result == CURLE_ABORTED_BY_CALLBACK && !icon_stop.load()) {
			return IconDownloadResult::Deferred;
		}
		long status = 0;
		curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
		int width, height;
		if (result != CURLE_OK || status != 200 || icon_stop.load() || bytes.empty() ||
			!stbi_info_from_memory(bytes.data(), bytes.size(), &width, &height, nullptr) ||
			width <= 0 || height <= 0 || width > 1024 || height > 1024) {
			return IconDownloadResult::Failed;
		}

		sceIoMkdir(dir, 0777);
		const char *temp = "ux0:data/VitaDB/icons/.download.tmp";
		SceUID fd = sceIoOpen(temp, SCE_O_WRONLY | SCE_O_TRUNC | SCE_O_CREAT, 0777);
		if (fd < 0) {
			return IconDownloadResult::Failed;
		}
		bool complete = sceIoWrite(fd, bytes.data(), bytes.size()) == (int)bytes.size();
		int closed = sceIoClose(fd);
		if (!complete || closed < 0 || sceIoRename(temp, path) < 0) {
			sceIoRemove(temp);
			return IconDownloadResult::Failed;
		}
	}

	FILE *index = fopen("ux0:data/VitaDB/icons.db", "a");
	if (index) {
		fprintf(index, "%s\n", path);
		fclose(index);
	}
	return IconDownloadResult::Complete;
}

static int app_icon_worker(unsigned int args, void *arg) {
	sceKernelLockMutex(network_mutex, 1, nullptr);
	CURL *curl = curl_easy_init();
	if (!curl) {
		sceKernelUnlockMutex(network_mutex, 1);
		sceKernelLockMutex(icon_mutex, 1, nullptr);
		icon_worker_failed = true;
		sceKernelUnlockMutex(icon_mutex, 1);
		return sceKernelExitThread(0);
	}
	curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
	curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 0L);
	curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0L);
	curl_easy_setopt(curl, CURLOPT_SSLVERSION, CURL_SSLVERSION_TLSv1_2);
	curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 8L);
	curl_easy_setopt(curl, CURLOPT_TIMEOUT, 15L);
	curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
	curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 5L);
	curl_easy_setopt(curl, CURLOPT_FAILONERROR, 1L);
	curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_icon);
	curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
	curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, icon_progress);
	sceKernelUnlockMutex(network_mutex, 1);

	while (!icon_stop.load()) {
		if (foreground_requests.load() != 0) {
			sceKernelDelayThread(50000);
			continue;
		}
		sceKernelLockMutex(icon_mutex, 1, nullptr);
		if (icon_queue.empty()) {
			sceKernelUnlockMutex(icon_mutex, 1);
			sceKernelWaitSema(icon_work, 1, nullptr);
			continue;
		}
		std::string name = std::move(icon_queue.front());
		icon_queue.pop_front();
		sceKernelUnlockMutex(icon_mutex, 1);

		sceKernelLockMutex(network_mutex, 1, nullptr);
		IconDownloadResult result = foreground_requests.load() != 0 || icon_stop.load()
			? IconDownloadResult::Deferred : download_app_icon(curl, name);
		sceKernelUnlockMutex(network_mutex, 1);

		sceKernelLockMutex(icon_mutex, 1, nullptr);
		if (result == IconDownloadResult::Complete) {
			missing_app_icons.erase(name);
			++icon_downloaded;
		}
		if (result == IconDownloadResult::Deferred) {
			icon_queue.push_front(std::move(name));
		} else {
			--icon_pending;
		}
		sceKernelUnlockMutex(icon_mutex, 1);
	}
	sceKernelLockMutex(network_mutex, 1, nullptr);
	curl_easy_cleanup(curl);
	sceKernelUnlockMutex(network_mutex, 1);
	return sceKernelExitThread(0);
}

static bool start_app_icon_worker() {
	icon_mutex = sceKernelCreateMutex("VitaDB Icon Queue", 0, 0, nullptr);
	if (icon_mutex < 0) {
		return false;
	}
	icon_work = sceKernelCreateSema("VitaDB Icon Work", 0, 0, 1, nullptr);
	if (icon_work >= 0) {
		icon_stop.store(false);
		icon_thread = sceKernelCreateThread("VitaDB Icon Downloader", app_icon_worker, 0x10000110, 0x40000, 0, 0, nullptr);
		if (icon_thread >= 0) {
			if (sceKernelStartThread(icon_thread, 0, nullptr) >= 0) {
				return true;
			}
			sceKernelDeleteThread(icon_thread);
			icon_thread = -1;
		}
		sceKernelDeleteSema(icon_work);
		icon_work = -1;
	}
	sceKernelDeleteMutex(icon_mutex);
	icon_mutex = -1;
	return false;
}

void queue_app_icons(const std::vector<std::string> &icons) {
	if (icons.empty() || (icon_thread < 0 && !start_app_icon_worker())) {
		return;
	}
	sceKernelLockMutex(icon_mutex, 1, nullptr);
	if (!icon_pending) {
		icon_downloaded = icon_total = 0;
	}
	for (const auto &name : icons) {
		if (name.size() >= 2 && name[0] != '.' &&
			name.find_first_not_of("0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ._-") == std::string::npos &&
			missing_app_icons.insert(name).second) {
			icon_queue.push_back(name);
			++icon_total;
			++icon_pending;
		}
	}
	sceKernelUnlockMutex(icon_mutex, 1);
	sceKernelSignalSema(icon_work, 1);
}

bool app_icon_is_missing(const char *name) {
	if (icon_mutex < 0) {
		return false;
	}
	sceKernelLockMutex(icon_mutex, 1, nullptr);
	bool missing = missing_app_icons.count(name) != 0;
	sceKernelUnlockMutex(icon_mutex, 1);
	return missing;
}

bool get_app_icon_download_progress(unsigned &downloaded, unsigned &total) {
	if (icon_mutex < 0) {
		return false;
	}
	sceKernelLockMutex(icon_mutex, 1, nullptr);
	downloaded = icon_downloaded;
	total = icon_total;
	bool active = icon_pending > 0 && !icon_worker_failed;
	sceKernelUnlockMutex(icon_mutex, 1);
	return active;
}

void stop_app_icon_downloads() {
	if (icon_thread < 0) {
		return;
	}
	icon_stop.store(true);
	sceKernelSignalSema(icon_work, 1);
	sceKernelWaitThreadEnd(icon_thread, nullptr, nullptr);
	sceKernelDeleteThread(icon_thread);
	sceKernelDeleteSema(icon_work);
	sceKernelDeleteMutex(icon_mutex);
	icon_thread = -1;
	icon_work = -1;
	icon_mutex = -1;
	icon_queue.clear();
	missing_app_icons.clear();
	icon_downloaded = icon_total = icon_pending = 0;
	icon_worker_failed = false;
}

static size_t write_cb(void *ptr, size_t size, size_t nmemb, void *stream) {
	if (is_canceled) {
		return 0;
	}
	
	if (is_cancelable) {
		SceCtrlData pad;
		sceCtrlPeekBufferPositive(0, &pad, 1);
		if (pad.buttons & SCE_CTRL_CANCEL) {
			is_canceled = true;
			return 0;
		}
	}
	if (total_bytes > MEM_BUFFER_SIZE || fh >= 0) {
		if (fh < 0) {
			fh = sceIoOpen(TEMP_DOWNLOAD_NAME, SCE_O_WRONLY | SCE_O_TRUNC | SCE_O_CREAT, 0777);
		}
		if (fh < 0 || sceIoWrite(fh, ptr, nmemb) != (int)nmemb) {
			package_download_failed = true;
			return 0;
		}
	} else {
		if (downloaded_bytes > MEM_BUFFER_SIZE || nmemb > MEM_BUFFER_SIZE - downloaded_bytes) {
			package_download_failed = true;
			return 0;
		}
		uint8_t *dst = &generic_mem_buffer[downloaded_bytes];
		sceClibMemcpy(dst, ptr, nmemb);
	}
	downloaded_bytes += nmemb;
	if (total_bytes < downloaded_bytes) {
		total_bytes = downloaded_bytes;
	}
	return nmemb;
}

static size_t write_video_cb(void *ptr, size_t size, size_t nmemb, void *stream) {
	if (is_canceled) {
		return 0;
	}
#ifdef DEBUG_NET
	sceClibPrintf("network.cpp: write_video_cb called while video_buffer_bytes is 0x%llX and downloaded_bytes is 0x%llX\n", video_buffer_bytes, downloaded_bytes);
#endif
	if (video_buffer_bytes + nmemb > VIDEO_DECODER_BUFFER_SIZE) { // Buffer fulled, buffer swap required
		sceClibMemcpy(&generic_mem_buffer[video_downloader_idx * VIDEO_DECODER_BUFFER_SIZE + video_buffer_bytes], ptr, VIDEO_DECODER_BUFFER_SIZE - video_buffer_bytes);
		video_downloader_idx = (video_downloader_idx + 1) % 2;
		
		// We wait until decoder has completely consumed at least a buffer prior to keep downloading new data
		while (video_downloader_idx == video_decoder_idx) {
			// If a request to stop current curl handle is found, we just intentionally cause curl to error out
			if (is_canceled) {
				return 0;
			}
			sceKernelDelayThread(1000);
		}
		
		sceClibMemcpy(&generic_mem_buffer[video_downloader_idx * VIDEO_DECODER_BUFFER_SIZE], (uint8_t *)ptr + (VIDEO_DECODER_BUFFER_SIZE - video_buffer_bytes), nmemb - (VIDEO_DECODER_BUFFER_SIZE - video_buffer_bytes));
		video_buffer_bytes = nmemb - (VIDEO_DECODER_BUFFER_SIZE - video_buffer_bytes);
		if (nmemb > (VIDEO_DECODER_BUFFER_SIZE - video_buffer_bytes)) {
			video_buffer_bytes = nmemb - (VIDEO_DECODER_BUFFER_SIZE - video_buffer_bytes);
		}
	} else {
		sceClibMemcpy(&generic_mem_buffer[video_downloader_idx * VIDEO_DECODER_BUFFER_SIZE + video_buffer_bytes], ptr, nmemb);
		video_buffer_bytes += nmemb;
	}
	downloaded_bytes += nmemb;
	return nmemb;
}

time_t download_tstamp = 0;
int response_code = 0;
static size_t header_cb(char *buffer, size_t size, size_t nitems, void *userdata) {
	size_t length = size * nitems;
	char line[512];
	if (length >= sizeof(line))
		return length;
	memcpy(line, buffer, length);
	line[length] = '\0';
	if (!strncasecmp(line, "Content-Length:", 15)) {
		unsigned long long response_length = 0;
		if (sscanf(line + 15, "%llu", &response_length) == 1) {
			total_bytes = response_length;
		}
	#ifdef DEBUG_NET
		sceClibPrintf("network.cpp: Detected total length of %llu bytes.\n", total_bytes);
	#endif
	} else if (!strncasecmp(line, "Json-Length:", 12)) {
		unsigned long long response_length = 0;
		if (sscanf(line + 12, "%llu", &response_length) == 1) {
			total_bytes = response_length;
		}
	#ifdef DEBUG_NET
		sceClibPrintf("network.cpp: Detected total length of %llu bytes.\n", total_bytes);
	#endif
	} else if (!strncasecmp(line, "Last-Modified:", 14)) {
		char date_string[128];
		const char *data_start = line + 14;
		while (*data_start == ' ' || *data_start == '\t')
			data_start++;
		size_t date_len = strlen(data_start);
		if (date_len >= sizeof(date_string)) {
			date_len = sizeof(date_string) - 1;
		}
		memcpy(date_string, data_start, date_len);
		date_string[date_len] = '\0';
		for (size_t i = 0; i < date_len; i++) {
			if (date_string[i] == '\r' || date_string[i] == '\n') {
				date_string[i] = '\0';
				break;
			}
		}
		time_t parsed_time = curl_getdate(date_string, NULL);
		if (parsed_time != -1) {
			download_tstamp = parsed_time;
#ifdef DEBUG_NET
			sceClibPrintf("network.cpp: Parsed Last-Modified timestamp: %d\n", download_tstamp);
#endif		
		}
	}
	return length;
}

static size_t header_dummy_cb(char *buffer, size_t size, size_t nitems, void *userdata) {
	return size * nitems;
}

// A single larger socket receive window avoids long TCP stalls on the Vita.
static int serial_socket_options(void *dummy, curl_socket_t fd, curlsocktype dummy2) {
	const int receive_buffer = 524288;
	setsockopt((int)fd, SOL_SOCKET, SO_RCVBUF, &receive_buffer, sizeof(receive_buffer));
	return CURL_SOCKOPT_OK;
}

struct transfer_state {
	uint64_t start_us;
	uint64_t last_progress_us;
	uint64_t last_poll_us;
	curl_off_t last_bytes;
};

struct resume_hdr {
	uint64_t first;
	uint64_t total;
	long status;
	bool content_range_valid;
	bool accepted;
};

static size_t resumed_header_cb(char *data, size_t size, size_t count, void *userdata) {
	resume_hdr *headers = (resume_hdr *)userdata;
	size_t length = size * count;
	char line[512];
	if (length >= sizeof(line))
		return length;
	memcpy(line, data, length);
	line[length] = '\0';
	if (!strncasecmp(line, "HTTP/", 5)) {
		const char *status = strchr(line, ' ');
		headers->status = status ? strtol(status + 1, NULL, 10) : 0;
		headers->content_range_valid = false;
		headers->accepted = false;
	} else if (!strncasecmp(line, "Content-Range:", 14)) {
		unsigned long long first = 0, last = 0, total = 0;
		if (sscanf(line + 14, " bytes %llu-%llu/%llu",
			&first, &last, &total) == 3 &&
			first == headers->first && last >= first &&
			total == headers->total && last < total)
			headers->content_range_valid = true;
	} else if ((line[0] == '\r' || line[0] == '\n') &&
		headers->status >= 200 && headers->status < 300) {
		headers->accepted = headers->status == 206 && headers->content_range_valid;
		if (!headers->accepted) {
			return 0; // Never append a full HTTP 200 response to a partial download.
		}
	}
	return length;
}

static int serial_progress_cb(void *userdata, curl_off_t, curl_off_t downloaded,
	curl_off_t, curl_off_t) {
	transfer_state *state = (transfer_state*)userdata;
	uint64_t now = (uint64_t)sceKernelGetSystemTimeWide();
	if (downloaded > state->last_bytes)
		state->last_progress_us = now;
	state->last_bytes = downloaded;
	// Force a fresh connection after four seconds without received bytes.
	if ((downloaded > 0 && now - state->last_progress_us >= 4000000ULL) ||
		(downloaded == 0 && now - state->start_us >= 12000000ULL))
		return 1;
	if (is_cancelable && now - state->last_poll_us >= 100000ULL) {
		SceCtrlData pad;
		if (sceCtrlPeekBufferPositive(0, &pad, 1) >= 0 && (pad.buttons & SCE_CTRL_CANCEL))
			is_canceled = true;
		state->last_poll_us = now;
	}
	return is_cancelable && is_canceled ? 1 : 0;
}

static CURLcode startDownload(const char *url, time_t timestamp = 0,
	bool reliable = false) {
	response_code = 0;
	download_tstamp = 0;
	curl_easy_reset(curl_handle);
	curl_easy_setopt(curl_handle, CURLOPT_NOSIGNAL, 1L);
	curl_easy_setopt(curl_handle, CURLOPT_URL, url);
	curl_easy_setopt(curl_handle, CURLOPT_HTTPGET, 1L);
	curl_easy_setopt(curl_handle, CURLOPT_USERAGENT, "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/58.0.3029.110 Safari/537.36");
	curl_easy_setopt(curl_handle, CURLOPT_SSL_VERIFYHOST, 0L);
	curl_easy_setopt(curl_handle, CURLOPT_SSL_VERIFYPEER, 0L);
	curl_easy_setopt(curl_handle, CURLOPT_SSLVERSION, CURL_SSLVERSION_TLSv1_2);
	curl_easy_setopt(curl_handle, CURLOPT_CONNECTTIMEOUT, 10L);
	curl_easy_setopt(curl_handle, CURLOPT_FOLLOWLOCATION, 1L);
	curl_easy_setopt(curl_handle, CURLOPT_NOPROGRESS, 1L);
	if (timestamp > 0) {
		curl_easy_setopt(curl_handle, CURLOPT_TIMECONDITION, (long)CURL_TIMECOND_IFMODSINCE);
		curl_easy_setopt(curl_handle, CURLOPT_TIMEVALUE, (long)timestamp);
	}
	curl_easy_setopt(curl_handle, CURLOPT_WRITEFUNCTION, write_cb);
	curl_easy_setopt(curl_handle, CURLOPT_WRITEDATA, bytes_string); // Dummy
	curl_easy_setopt(curl_handle, CURLOPT_HEADERFUNCTION, downloaded_bytes ? header_dummy_cb : header_cb);
	curl_easy_setopt(curl_handle, CURLOPT_HEADERDATA, bytes_string); // Dummy
	curl_easy_setopt(curl_handle, CURLOPT_RESUME_FROM, downloaded_bytes);
	curl_easy_setopt(curl_handle, CURLOPT_BUFFERSIZE, 524288);
	if (strstr(url, "/vitadb/get_psarc_url.php") || strstr(url, "/vitadb/get_psarc_data.php")) {
		curl_easy_setopt(curl_handle, CURLOPT_SOCKOPTFUNCTION, serial_socket_options);
	}
	transfer_state transfer = {};
	resume_hdr resume_headers = {};
	if (reliable) {
		transfer.start_us = (uint64_t)sceKernelGetSystemTimeWide();
		transfer.last_progress_us = transfer.start_us;
		curl_easy_setopt(curl_handle, CURLOPT_NOPROGRESS, 0L);
		curl_easy_setopt(curl_handle, CURLOPT_XFERINFOFUNCTION, serial_progress_cb);
		curl_easy_setopt(curl_handle, CURLOPT_XFERINFODATA, &transfer);
		curl_easy_setopt(curl_handle, CURLOPT_LOW_SPEED_LIMIT, 1024L);
		curl_easy_setopt(curl_handle, CURLOPT_LOW_SPEED_TIME, 8L);
		curl_easy_setopt(curl_handle, CURLOPT_FRESH_CONNECT, 1L);
		curl_easy_setopt(curl_handle, CURLOPT_FORBID_REUSE, 1L);
		curl_easy_setopt(curl_handle, CURLOPT_FAILONERROR, 1L);
		if (downloaded_bytes > 0) {
			resume_headers.first = downloaded_bytes;
			resume_headers.total = total_bytes;
			curl_easy_setopt(curl_handle, CURLOPT_HEADERFUNCTION, resumed_header_cb);
			curl_easy_setopt(curl_handle, CURLOPT_HEADERDATA, &resume_headers);
		}
	}
	struct curl_slist *headerchunk = NULL;
	headerchunk = curl_slist_append(headerchunk, "Accept: */*");
	headerchunk = curl_slist_append(headerchunk, "Content-Type: application/json");
	headerchunk = curl_slist_append(headerchunk, "User-Agent: Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/58.0.3029.110 Safari/537.36");
	headerchunk = curl_slist_append(headerchunk, "Content-Length: 0");
	curl_easy_setopt(curl_handle, CURLOPT_HTTPHEADER, headerchunk);
	uint64_t bytes_before = downloaded_bytes;
	CURLcode res = curl_easy_perform(curl_handle);
	if (res == CURLE_OK) {
		curl_easy_getinfo(curl_handle, CURLINFO_RESPONSE_CODE, &response_code);
	}
	if (reliable && res == CURLE_OK) {
		long http_status = 0;
		curl_easy_getinfo(curl_handle, CURLINFO_RESPONSE_CODE, &http_status);
		if (http_status < 200 || http_status >= 300) {
			res = CURLE_HTTP_RETURNED_ERROR;
		}
		if (bytes_before > 0 && !resume_headers.accepted) {
			res = CURLE_HTTP_RETURNED_ERROR;
		}
	}
	curl_slist_free_all(headerchunk);
	return res;
}

static int stream_progress(void *, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
	return is_canceled;
}

static void startStream(const char *url) {
	curl_easy_reset(curl_handle);
	curl_easy_setopt(curl_handle, CURLOPT_NOSIGNAL, 1L);
	curl_easy_setopt(curl_handle, CURLOPT_URL, url);
	curl_easy_setopt(curl_handle, CURLOPT_HTTPGET, 1L);
	curl_easy_setopt(curl_handle, CURLOPT_USERAGENT, "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/58.0.3029.110 Safari/537.36");
	curl_easy_setopt(curl_handle, CURLOPT_SSL_VERIFYHOST, 0L);
	curl_easy_setopt(curl_handle, CURLOPT_SSL_VERIFYPEER, 0L);
	curl_easy_setopt(curl_handle, CURLOPT_SSLVERSION, CURL_SSLVERSION_TLSv1_2);
	curl_easy_setopt(curl_handle, CURLOPT_CONNECTTIMEOUT, 10L);
	curl_easy_setopt(curl_handle, CURLOPT_FOLLOWLOCATION, 1L);
	curl_easy_setopt(curl_handle, CURLOPT_NOPROGRESS, 0L);
	curl_easy_setopt(curl_handle, CURLOPT_XFERINFOFUNCTION, stream_progress);
	curl_easy_setopt(curl_handle, CURLOPT_WRITEFUNCTION, write_video_cb);
	curl_easy_setopt(curl_handle, CURLOPT_WRITEDATA, bytes_string); // Dummy
	curl_easy_setopt(curl_handle, CURLOPT_HEADERFUNCTION, downloaded_bytes ? header_dummy_cb : header_cb);
	curl_easy_setopt(curl_handle, CURLOPT_HEADERDATA, bytes_string); // Dummy
	curl_easy_setopt(curl_handle, CURLOPT_RESUME_FROM, downloaded_bytes);
	curl_easy_setopt(curl_handle, CURLOPT_BUFFERSIZE, 524288);
	struct curl_slist *headerchunk = NULL;
	headerchunk = curl_slist_append(headerchunk, "Accept: */*");
	headerchunk = curl_slist_append(headerchunk, "Content-Type: application/json");
	headerchunk = curl_slist_append(headerchunk, "User-Agent: Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/58.0.3029.110 Safari/537.36");
	headerchunk = curl_slist_append(headerchunk, "Content-Length: 0");
	curl_easy_setopt(curl_handle, CURLOPT_HTTPHEADER, headerchunk);
	curl_easy_perform(curl_handle);
	curl_slist_free_all(headerchunk);
}

int appListThread(unsigned int args, void *arg) {
	lock_foreground_network();
	response_code = 0;
	is_cancelable = false;
	is_canceled = false;
	curl_handle = curl_easy_init();
	downloader_pass = 1;
	downloaded_bytes = 0;
	fh = -1;
	time_t timestamp = 0;

	SceIoStat stat;
	if (sceIoGetstat("ux0:data/VitaDB/apps.json", &stat) >= 0) {
		total_bytes = stat.st_size;
		SceUID fh2 = sceIoOpen("ux0:data/VitaDB/apps.stamp", SCE_O_RDONLY, 0777);
		if (fh2 > 0) {
			sceIoRead(fh2, &timestamp, sizeof(time_t));
			sceIoClose(fh2);
		}
	} else {
		total_bytes = 12 * 1024;
	}

	while (downloaded_bytes < total_bytes && response_code != 304) {
		startDownload("https://www.rinnegatamante.eu/vitadb/list_hbs_json.php", timestamp);
	}

	if (downloaded_bytes > 12 * 1024 && response_code != 304) {
		fh = sceIoOpen("ux0:data/VitaDB/apps.json", SCE_O_WRONLY | SCE_O_TRUNC | SCE_O_CREAT, 0777);
		sceIoWrite(fh, generic_mem_buffer, downloaded_bytes);
		sceIoClose(fh);
		fh = sceIoOpen("ux0:data/VitaDB/apps.stamp", SCE_O_WRONLY | SCE_O_TRUNC | SCE_O_CREAT, 0777);
		sceIoWrite(fh, &download_tstamp, sizeof(time_t));
		sceIoClose(fh);
	}
	downloaded_bytes = total_bytes;
	curl_easy_cleanup(curl_handle);
	unlock_foreground_network();
	return sceKernelExitThread(0);
}

int appPspListThread(unsigned int args, void *arg) {
	lock_foreground_network();
	response_code = 0;
	is_cancelable = false;
	is_canceled = false;
	curl_handle = curl_easy_init();
	downloader_pass = 1;
	downloaded_bytes = 0;
	fh = -1;
	time_t timestamp = 0;

	SceIoStat stat;
	if (sceIoGetstat("ux0:data/VitaDB/psp_apps.json", &stat) >= 0) {
		total_bytes = stat.st_size;
		SceUID fh2 = sceIoOpen("ux0:data/VitaDB/psp_apps.stamp", SCE_O_RDONLY, 0777);
		if (fh2 > 0) {
			sceIoRead(fh2, &timestamp, sizeof(time_t));
			sceIoClose(fh2);
		}
	} else {
		total_bytes = 12 * 1024;
	}

	while (downloaded_bytes < total_bytes && response_code != 304) {
		startDownload("https://www.rinnegatamante.eu/vitadb/list_psp_hbs_json.php", timestamp);
	}

	if (downloaded_bytes > 12 * 1024 && response_code != 304) {
		fh = sceIoOpen("ux0:data/VitaDB/psp_apps.json", SCE_O_WRONLY | SCE_O_TRUNC | SCE_O_CREAT, 0777);
		sceIoWrite(fh, generic_mem_buffer, downloaded_bytes);
		sceIoClose(fh);
		fh = sceIoOpen("ux0:data/VitaDB/psp_apps.stamp", SCE_O_WRONLY | SCE_O_TRUNC | SCE_O_CREAT, 0777);
		sceIoWrite(fh, &download_tstamp, sizeof(time_t));
		sceIoClose(fh);
	}
	downloaded_bytes = total_bytes;
	curl_easy_cleanup(curl_handle);
	unlock_foreground_network();
	return sceKernelExitThread(0);
}

int downloadMemThread(unsigned int args, void *arg) {
	lock_foreground_network();
	curl_handle = curl_easy_init();
	//printf("downloading %s\n", generic_url);
	char *url = (char *)generic_url;
	char *space = strstr(url, " ");
	char *s = url;
	char final_url[512] = "";
	fh = -1;
	while (space) {
		space[0] = 0;
		sprintf(final_url, "%s%s%%20", final_url, s);
		space[0] = ' ';
		s = space + 1;
		space = strstr(s, " ");
	}
	sprintf(final_url, "%s%s", final_url, s);
	//printf("starting download of %s\n", final_url);
	downloader_pass = 1;
	downloaded_bytes = 0;
	total_bytes = 20;
	startDownload(final_url);
	while (downloaded_bytes < total_bytes) {
		startDownload(final_url);
	}
	downloaded_bytes = total_bytes;
	generic_mem_buffer[downloaded_bytes] = 0;
	curl_easy_cleanup(curl_handle);
	unlock_foreground_network();
	return sceKernelExitDeleteThread(0);
}

int streamMemThread(unsigned int args, void *arg) {
	lock_foreground_network();
	if (is_canceled) {
		unlock_foreground_network();
		return 0;
	}
	curl_handle = curl_easy_init();
	//printf("streaming %s\n", generic_url);
	char *url = (char *)generic_url;
	char *space = strstr(url, " ");
	char *s = url;
	char final_url[512] = "";
	fh = -1;
	while (space) {
		space[0] = 0;
		sprintf(final_url, "%s%s%%20", final_url, s);
		space[0] = ' ';
		s = space + 1;
		space = strstr(s, " ");
	}
	sprintf(final_url, "%s%s", final_url, s);
	//printf("starting stream of %s\n", final_url);
	downloader_pass = 1;
	downloaded_bytes = 0;
	video_buffer_bytes = 0;
	video_downloader_idx = 0;
	video_decoder_idx = 0;
	total_bytes = 0xFFFFFFFF;
	while (!is_canceled && curl_handle && downloaded_bytes < total_bytes) {
		const uint64_t before = downloaded_bytes;
		startStream(final_url);
		if (downloaded_bytes == before)
			break;
	}
	total_bytes = downloaded_bytes;
	curl_easy_cleanup(curl_handle);
	unlock_foreground_network();
	return 0;
}

int downloadThread(unsigned int args, void *arg) {
	lock_foreground_network();
	//printf("downloading %s\n", generic_url);
	char *url = (char *)generic_url;
	char *space = strstr(url, " ");
	char *s = url;
	char final_url[512] = "";
	fh = -1;
	while (space) {
		space[0] = 0;
		sprintf(final_url, "%s%s%%20", final_url, s);
		space[0] = ' ';
		s = space + 1;
		space = strstr(s, " ");
	}
	sprintf(final_url, "%s%s", final_url, s);
	//printf("starting download of %s\n", final_url);
	downloader_pass = 1;
	downloaded_bytes = 0;
	total_bytes = 180;
	// Only PSARC packages use the more aggressive timeout and safe resume path.
	const bool reliable = strstr(final_url, "/vitadb/get_psarc_url.php") || strstr(final_url, "/vitadb/get_psarc_data.php");
	const uint64_t started = (uint64_t)sceKernelGetSystemTimeWide();
	int attempts = 0;
	int empty_attempts = 0;
	curl_handle = curl_easy_init();
	if (!curl_handle) {
		package_download_failed = true;
		goto ABORT_DOWNLOAD;
	}
	do {
		uint64_t before = downloaded_bytes;
		CURLcode result = startDownload(final_url, 0, reliable);
		if (is_cancelable && is_canceled) {
			goto ABORT_DOWNLOAD;
		}
		if (package_download_failed) {
			break;
		}
		if (reliable && (result == CURLE_HTTP_RETURNED_ERROR || (result != CURLE_OK && downloaded_bytes >= total_bytes))) {
			package_download_failed = true;
			break;
		}
		if (reliable && downloaded_bytes < total_bytes) {
			empty_attempts = downloaded_bytes == before ? empty_attempts + 1 : 0;
			if (++attempts >= 12 || empty_attempts >= 3 || (uint64_t)sceKernelGetSystemTimeWide() - started >= 120000000ULL) {
				package_download_failed = true;
				break;
			}
			sceKernelDelayThread(250000);
		}
	} while (downloaded_bytes < total_bytes);
	if (!package_download_failed && !is_canceled && downloaded_bytes > 180 && total_bytes <= MEM_BUFFER_SIZE) {
		fh = sceIoOpen(TEMP_DOWNLOAD_NAME, SCE_O_WRONLY | SCE_O_TRUNC | SCE_O_CREAT, 0777);
		if (fh < 0 || sceIoWrite(fh, generic_mem_buffer, downloaded_bytes) !=
			(int)downloaded_bytes)
			package_download_failed = true;
	} else if (reliable && downloaded_bytes <= 180) {
		package_download_failed = true;
	}
ABORT_DOWNLOAD:
	if (fh >= 0 && sceIoClose(fh) < 0) {
		package_download_failed = true;
	}
	if (package_download_failed || is_canceled) {
		sceIoRemove(TEMP_DOWNLOAD_NAME);
	}
	downloaded_bytes = total_bytes;
	if (curl_handle) {
		curl_easy_cleanup(curl_handle);
	}
	unlock_foreground_network();
	package_download_done = true;
	return sceKernelExitDeleteThread(0);
}

bool download_file(char *url, char *text, bool cancelable, int custom_index, int custom_num_passes, GLuint bg_tex) {
	is_canceled = false;
	is_cancelable = cancelable;
	package_download_done = false;
	package_download_failed = false;
	SceUID thd = sceKernelCreateThread("Generic Downloader", &downloadThread, 0x10000100, 0x100000, 0, 0, NULL);
	if (thd < 0) {
		return false;
	}
	sprintf((char *)generic_url, url);
	sceKernelStartThread(thd, 0, NULL);
	do {
		int pass_idx = custom_index >= 0 ? custom_index : downloader_pass;
		int num_passes = custom_num_passes >= 0 ? custom_num_passes : 1;
		draw_downloader_dialog(pass_idx, downloaded_bytes, total_bytes, text, num_passes, true, bg_tex);
	} while (!package_download_done);
	
	if (is_cancelable) {
		return !is_canceled && !package_download_failed;
	}

	return !package_download_failed;
}

void silent_download(char *url) {
	is_canceled = false;
	is_cancelable = false;
	SceKernelThreadInfo info;
	info.size = sizeof(SceKernelThreadInfo);
	int res = 0;
	SceUID thd = sceKernelCreateThread("Generic Downloader", &downloadMemThread, 0x10000100, 0x100000, 0, 0, NULL);
	sprintf((char *)generic_url, url);
	sceKernelStartThread(thd, 0, NULL);
	do {
		res = sceKernelGetThreadInfo(thd, &info);
	} while (info.status <= SCE_THREAD_DORMANT && res >= 0);
}

void early_download_file(char *url, char *text) {
	is_canceled = false;
	is_cancelable = false;
	package_download_failed = false;
	SceKernelThreadInfo info;
	info.size = sizeof(SceKernelThreadInfo);
	int res = 0;
	SceUID thd = sceKernelCreateThread("Generic Downloader", &downloadThread, 0x10000100, 0x100000, 0, 0, NULL);
	sprintf((char *)generic_url, url);
	sceKernelStartThread(thd, 0, NULL);
	init_progressbar_dialog(text);
	do {
		sceKernelPowerTick(SCE_KERNEL_POWER_TICK_DEFAULT);
		sceMsgDialogProgressBarSetValue(SCE_MSG_DIALOG_PROGRESSBAR_TARGET_BAR_DEFAULT, (((float)downloaded_bytes / (float)total_bytes) * 100.0f));
		vglSwapBuffers(GL_TRUE);
		res = sceKernelGetThreadInfo(thd, &info);
	} while (info.status <= SCE_THREAD_DORMANT && res >= 0);
	sceMsgDialogClose();
	int status = sceMsgDialogGetStatus();
	do {
		vglSwapBuffers(GL_TRUE);
		status = sceMsgDialogGetStatus();
	} while (status != SCE_COMMON_DIALOG_STATUS_FINISHED);
	sceMsgDialogTerm();
}

bool stream_video(const char *url) {
	is_canceled = false;
	is_cancelable = true;
	total_bytes = 0xFFFFFFFF;
	downloaded_bytes = 0;
	video_stream_thid = sceKernelCreateThread("Video Streamer", &streamMemThread, 0x10000100, 0x100000, 0, 0, NULL);
	if (video_stream_thid < 0)
		return false;
	snprintf((char *)generic_url, sizeof(generic_url), "%s", url);
	if (sceKernelStartThread(video_stream_thid, 0, NULL) < 0) {
		sceKernelDeleteThread(video_stream_thid);
		video_stream_thid = -1;
		return false;
	}
	return true;
}
