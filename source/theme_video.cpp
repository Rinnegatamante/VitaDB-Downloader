#include <vitasdk.h>
#include <psp2/videodec.h>
#include <taihen.h>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <vector>

#include "theme_video.h"

#ifdef DEBUG_THEME_VIDEO
#define THEME_LOG(...) sceClibPrintf(__VA_ARGS__)
#else
#define THEME_LOG(...) ((void)0)
#endif

// minimp4, CC0, revision 741a704744895416258daef4a789965c528130c2.
#define MINIMP4_IMPLEMENTATION
#include "minimp4.h"

using Movie = SceVideodecQueryInitInfo;
constexpr auto avc_codec = SCE_VIDEODEC_TYPE_HW_AVCDEC;
constexpr unsigned avc_width = 1280;
constexpr unsigned avc_height = 720;
constexpr unsigned avc_references = 4;

extern "C" {
int sceVideodecSetConfig(SceVideodecType codec, unsigned flags);
int sceAvcdecDecodeFlush(SceAvcdecCtrl *decoder);
int sceAvcdecDecodeStop(SceAvcdecCtrl *decoder, SceAvcdecArrayPicture *pictures);
}

namespace {
// AvPlayer normally owns its AVC library. The app owns the two-slot library
// instead, so the player's decoder can be deleted without terminating the theme.
struct DecoderHook {
	uint32_t nid;
	const void *function;
	tai_hook_ref_t ref = 0;
	SceUID id = -1;

	DecoderHook(uint32_t nid, const void *function) : nid(nid), function(function) {}

	template<typename... Args>
	int original(Args... args) const {
		auto hook = reinterpret_cast<const struct _tai_hook_user *>(ref);
		auto next = reinterpret_cast<const struct _tai_hook_user *>(hook->next);
		return reinterpret_cast<int (*)(Args...)>(next ? next->func : hook->old)(args...);
	}
};

std::atomic<bool> shared_library{false};
int avplayer_query(SceVideodecType codec, const Movie *config, uint32_t *size);
int avplayer_init(SceVideodecType codec, void *ctrl, const Movie *config);
int avplayer_term(SceVideodecType codec);

DecoderHook query_hook(0x6731BB2D, reinterpret_cast<const void *>(avplayer_query));
DecoderHook init_hook(0x230A78FF, reinterpret_cast<const void *>(avplayer_init));
DecoderHook term_hook(0x3A5F4924, reinterpret_cast<const void *>(avplayer_term));
DecoderHook *const hooks[] = {&query_hook, &init_hook, &term_hook};

int avplayer_query(SceVideodecType codec, const Movie *config, uint32_t *size) {
	if (codec != avc_codec || !shared_library.load())
		return query_hook.original(codec, config, size);
	if (config->hwAvc.horizontal > avc_width || config->hwAvc.vertical > avc_height ||
	    config->hwAvc.numOfRefFrames > avc_references)
		return SCE_VIDEODEC_ERROR_UNSUPPORT_IMAGE_SIZE;
	// AvPlayer still needs a valid unmap block for its own allocations.
	// It doesn't need to reserve the shared library's work memory a second time.
	*size = 0x40000;
	return 0;
}

int avplayer_init(SceVideodecType codec, void *ctrl, const Movie *config) {
	if (codec != avc_codec || !shared_library.load())
		return init_hook.original(codec, ctrl, config);
	THEME_LOG("theme: AvPlayer acquired a slot\n");
	return 0;
}

int avplayer_term(SceVideodecType codec) {
	if (codec != avc_codec || !shared_library.load())
		return term_hook.original(codec);
	THEME_LOG("theme: AvPlayer released its slot\n");
	return 0;
}

void release_avc_library() {
	if (shared_library.exchange(false))
		sceVideodecTermLibrary(avc_codec);
	for (auto hook : hooks) {
		if (hook->id >= 0) {
			taiHookRelease(hook->id, hook->ref);
			hook->id = -1;
		}
	}
}

bool acquire_avc_library() {
	for (auto hook : hooks) {
		hook->id = taiHookFunctionImport(&hook->ref, "SceAvPlayer", 0x163C3727, hook->nid, hook->function);
		THEME_LOG("theme: hook %08x = %08x\n", hook->nid, hook->id);
		if (hook->id < 0) {
			release_avc_library();
			return false;
		}
	}

	Movie config = {};
	config.hwAvc = {sizeof(config.hwAvc), avc_width, avc_height, avc_references, 2};
	const int configured = sceVideodecSetConfig(avc_codec, 2);
	const int initialized = configured >= 0 ? sceVideodecInitLibrary(avc_codec, &config.hwAvc) : configured;
	THEME_LOG("theme: configure=%08x init=%08x\n", configured, initialized);
	if (initialized < 0) {
		sceVideodecSetConfig(avc_codec, 1);
		release_avc_library();
		return false;
	}
	shared_library.store(true);
	return true;
}

constexpr unsigned buffer_count = 4;
constexpr int no_picture = -1;
constexpr int pending_picture = -2;
constexpr uint8_t start_code[] = {0, 0, 0, 1};

struct ThemeVideo {
	SceUID file = -1;
	SceOff file_size = 0;
	MP4D_demux_t mp4 = {};
	bool mp4_open = false;
	uint8_t read_cache[8192];
	int64_t cache_offset = -1;
	unsigned cache_size = 0;
	unsigned track = 0, length_size = 0, sample_index = 0;
	unsigned width = 0, height = 0, pitch = 0, padded_height = 0;
	std::vector<uint8_t> config_nals, sample, packet;
	SceAvcdecCtrl decoder = {};
	bool decoder_open = false;
	void *decoder_memory = nullptr;
	void *buffers[buffer_count] = {};
	GLuint textures[buffer_count] = {};
	SceUID worker = -1, work = -1;
	std::atomic<bool> stopping{false};
	std::atomic<int> result{no_picture};
	int display_slot = no_picture;
	unsigned requested_slot = 0;
	unsigned frame_interval = 0;
	uint64_t next_decode = 0;
	bool requested = false;
} theme;

int read_mp4(int64_t offset, void *dest, size_t size, void *) {
	if (offset < 0 || offset > theme.file_size || size > theme.file_size - offset)
		return 1;
	if (size > sizeof(theme.read_cache))
		return sceIoPread(theme.file, dest, size, offset) != static_cast<int>(size);
	if (offset < theme.cache_offset || theme.cache_offset < 0 ||
	    offset - theme.cache_offset + size > theme.cache_size) {
		const size_t available = theme.file_size - offset < sizeof(theme.read_cache)
			? theme.file_size - offset : sizeof(theme.read_cache);
		const int count = sceIoPread(theme.file, theme.read_cache, available, offset);
		if (count < 0 || static_cast<size_t>(count) < size)
			return 1;
		theme.cache_offset = offset;
		theme.cache_size = count;
	}
	memcpy(dest, theme.read_cache + (offset - theme.cache_offset), size);
	return 0;
}

void append_nal(std::vector<uint8_t> &dest, const uint8_t *nal, unsigned size) {
	dest.insert(dest.end(), start_code, start_code + sizeof(start_code));
	dest.insert(dest.end(), nal, nal + size);
}

bool load_theme_track() {
	for (unsigned i = 0; i < theme.mp4.track_count; ++i) {
		const auto &track = theme.mp4.track[i];
		THEME_LOG("theme: track %u handler=%08x type=%x timescale=%u samples=%u size=%ux%u\n",
			i, track.handler_type, track.object_type_indication, track.timescale, track.sample_count,
			track.SampleDescription.video.width, track.SampleDescription.video.height);
		if (track.handler_type != MP4D_HANDLER_TYPE_VIDE ||
		    track.object_type_indication != MP4_OBJECT_TYPE_AVC || !track.timescale || !track.sample_count)
			continue;

		theme.track = i;
		theme.width = track.SampleDescription.video.width;
		theme.height = track.SampleDescription.video.height;
		theme.length_size = track.CodecDescription.avc1.lengthSizeMinusOne + 1;
		if (theme.width < 64 || theme.height < 64 || theme.width > avc_width || theme.height > avc_height)
			return false;

		for (int index = 0, size; ; ++index) {
			const auto sps = static_cast<const uint8_t *>(MP4D_read_sps(&theme.mp4, i, index, &size));
			if (!sps)
				break;
			append_nal(theme.config_nals, sps, size);
		}
		const bool has_sps = !theme.config_nals.empty();
		for (int index = 0, size; ; ++index) {
			const auto pps = static_cast<const uint8_t *>(MP4D_read_pps(&theme.mp4, i, index, &size));
			if (!pps)
				return index && has_sps;
			append_nal(theme.config_nals, pps, size);
		}
	}
	return false;
}

bool read_access_unit(unsigned index, SceAvcdecAu &au) {
	unsigned bytes, dts, pts, duration;
	int sync;
	const auto offset = MP4D_frame_offset(&theme.mp4, theme.track, index, &bytes, &dts, &pts, &duration, &sync);
	if (!bytes || offset >= static_cast<uint64_t>(theme.file_size) || bytes > theme.file_size - offset)
		return false;
	theme.sample.resize(bytes);
	if (sceIoPread(theme.file, theme.sample.data(), bytes, offset) != static_cast<int>(bytes))
		return false;

	const unsigned timescale = theme.mp4.track[theme.track].timescale;
	const uint64_t pts90k = static_cast<uint64_t>(pts) * 90000 / timescale;
	const uint64_t dts90k = static_cast<uint64_t>(dts) * 90000 / timescale;
	theme.frame_interval = duration ? static_cast<uint64_t>(duration) * 1000000 / timescale : 33333;
	theme.packet.clear();
	if (sync || index == 0)
		theme.packet.insert(theme.packet.end(), theme.config_nals.begin(), theme.config_nals.end());

	const uint8_t *pos = theme.sample.data();
	const uint8_t *end = pos + bytes;
	while (static_cast<size_t>(end - pos) >= theme.length_size) {
		unsigned length = 0;
		for (unsigned i = 0; i < theme.length_size; ++i)
			length = (length << 8) | *pos++;
		if (!length || length > static_cast<size_t>(end - pos))
			return false;
		append_nal(theme.packet, pos, length);
		pos += length;
	}
	if (pos != end || theme.packet.empty())
		return false;
	au = {{static_cast<uint32_t>(pts90k >> 32), static_cast<uint32_t>(pts90k)},
	      {static_cast<uint32_t>(dts90k >> 32), static_cast<uint32_t>(dts90k)},
	      {theme.packet.data(), static_cast<uint32_t>(theme.packet.size())}};
	return true;
}

int decode_theme_frame(unsigned slot) {
	SceAvcdecPicture picture = {};
	picture.size = sizeof(picture);
	picture.frame.pixelType = SCE_AVCDEC_PIXELFORMAT_YUV420_PACKED_RASTER;
	picture.frame.framePitch = picture.frame.frameWidth = theme.pitch;
	picture.frame.frameHeight = theme.padded_height;
	picture.frame.pPicture[0] = theme.buffers[slot];
	SceAvcdecPicture *pictures[] = {&picture};
	SceAvcdecArrayPicture output = {0, 1, pictures};

	if (theme.sample_index == theme.mp4.track[theme.track].sample_count) {
		if (sceAvcdecDecodeStop(&theme.decoder, &output) >= 0 && output.numOfOutput)
			return slot;
		sceAvcdecDecodeFlush(&theme.decoder);
		theme.sample_index = 0;
	}

	SceAvcdecAu au;
	if (!read_access_unit(theme.sample_index, au)) {
		++theme.sample_index;
		return no_picture;
	}
	const int ret = sceAvcdecDecode(&theme.decoder, &au, &output);
	if (theme.sample_index < 3 || theme.sample_index % 60 == 0)
		THEME_LOG("theme: handle=%u sample=%u result=%08x output=%u\n", theme.decoder.handle,
			theme.sample_index, ret, output.numOfOutput);
	if (static_cast<unsigned>(ret) != SCE_AVCDEC_ERROR_ES_BUFFER_FULL)
		++theme.sample_index;
	return output.numOfOutput ? slot : no_picture;
}

int theme_video_worker(SceSize, void *) {
	while (sceKernelWaitSema(theme.work, 1, nullptr) >= 0 && !theme.stopping.load()) {
		// The draw thread publishes the slot before waking us, and only consumes it
		// once this result is available. No GL calls are made on this thread.
		theme.result.load(std::memory_order_acquire);
		theme.result.store(decode_theme_frame(theme.requested_slot), std::memory_order_release);
	}
	return 0;
}
}

void *video_alloc_aligned_vram(uint32_t size, uint32_t alignment) {
	void *base = vglAlloc(size + alignment + sizeof(void *), VGL_MEM_VRAM);
	if (!base)
		return nullptr;
	const auto address = reinterpret_cast<uintptr_t>(base) + sizeof(void *);
	auto result = reinterpret_cast<void **>((address + alignment - 1) & ~(alignment - 1));
	result[-1] = base;
	return result;
}

void video_free_aligned_vram(void *ptr) {
	vglFree(static_cast<void **>(ptr)[-1]);
}

bool theme_video_active() {
	return shared_library.load();
}

void theme_video_close() {
	if (theme.worker >= 0) {
		theme.stopping.store(true);
		sceKernelSignalSema(theme.work, 1);
		sceKernelWaitThreadEnd(theme.worker, nullptr, nullptr);
		sceKernelDeleteThread(theme.worker);
		theme.worker = -1;
	}
	if (theme.work >= 0) {
		sceKernelDeleteSema(theme.work);
		theme.work = -1;
	}
	if (theme.textures[0]) {
		glFinish();
		glDeleteTextures(buffer_count, theme.textures);
		memset(theme.textures, 0, sizeof(theme.textures));
	}
	for (auto &buffer : theme.buffers) {
		if (buffer)
			video_free_aligned_vram(buffer);
		buffer = nullptr;
	}
	if (theme.decoder_open) {
		sceAvcdecDeleteDecoder(&theme.decoder);
		theme.decoder_open = false;
	}
	theme.decoder = {};
	if (theme.decoder_memory) {
		video_free_aligned_vram(theme.decoder_memory);
		theme.decoder_memory = nullptr;
	}
	release_avc_library();
	if (theme.mp4_open) {
		MP4D_close(&theme.mp4);
		theme.mp4_open = false;
	}
	if (theme.file >= 0) {
		sceIoClose(theme.file);
		theme.file = -1;
	}
	theme.cache_offset = -1;
	theme.cache_size = 0;
	theme.sample_index = 0;
	theme.config_nals.clear();
	theme.display_slot = no_picture;
	theme.result.store(no_picture);
	theme.requested = false;
	theme.frame_interval = 33333;
	theme.next_decode = 0;
}

static bool open_theme_video(const char *path) {
	theme.file = sceIoOpen(path, SCE_O_RDONLY, 0);
	if (theme.file < 0)
		return false;
	theme.file_size = sceIoLseek(theme.file, 0, SCE_SEEK_END);
	if (theme.file_size <= 0 || !MP4D_open(&theme.mp4, read_mp4, nullptr, theme.file_size))
		return false;
	theme.mp4_open = true;
	if (!load_theme_track() || !acquire_avc_library())
		return false;

	theme.pitch = (theme.width + 31) & ~31;
	theme.padded_height = (theme.height + 15) & ~15;
	const SceAvcdecQueryDecoderInfo decoder_info = {theme.pitch, theme.padded_height, avc_references};
	SceAvcdecDecoderInfo memory_info = {};
	if (sceAvcdecQueryDecoderMemSize(avc_codec, &decoder_info, &memory_info) < 0)
		return false;
	// vitaGL already reserves the available CDRAM, so allocate the decoder's
	// working memory from that pool.
	theme.decoder_memory = video_alloc_aligned_vram(memory_info.frameMemSize, 0x100000);
	if (!theme.decoder_memory)
		return false;
	theme.decoder.frameBuf = {theme.decoder_memory, memory_info.frameMemSize};
	const int decoder_result = sceAvcdecCreateDecoder(avc_codec, &theme.decoder, &decoder_info);
	THEME_LOG("theme: create=%08x handle=%u\n", decoder_result, theme.decoder.handle);
	if (decoder_result < 0)
		return false;
	theme.decoder_open = true;

	glGenTextures(buffer_count, theme.textures);
	for (unsigned i = 0; i < buffer_count; ++i) {
		void *buffer = video_alloc_aligned_vram(theme.pitch * theme.padded_height * 3 / 2, 256);
		THEME_LOG("theme: buffer %u = %p\n", i, buffer);
		if (!buffer)
			return false;
		theme.buffers[i] = buffer;
		glBindTexture(GL_TEXTURE_2D, theme.textures[i]);
		glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 8, 8, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
		auto texture = vglGetGxmTexture(GL_TEXTURE_2D);
		if (sceGxmTextureInitLinear(texture, buffer, SCE_GXM_TEXTURE_FORMAT_YVU420P2_CSC1,
		    theme.pitch, theme.padded_height, 0) < 0)
			return false;
		sceGxmTextureSetMinFilter(texture, SCE_GXM_TEXTURE_FILTER_LINEAR);
		sceGxmTextureSetMagFilter(texture, SCE_GXM_TEXTURE_FILTER_LINEAR);
	}

	theme.work = sceKernelCreateSema("Theme video work", 0, 0, 1, nullptr);
	if (theme.work < 0)
		return false;
	theme.stopping.store(false);
	const auto worker = sceKernelCreateThread("Theme video decoder", theme_video_worker,
		0x10000100, 0x10000, 0, 0, nullptr);
	if (worker < 0)
		return false;
	if (sceKernelStartThread(worker, 0, nullptr) < 0) {
		sceKernelDeleteThread(worker);
		return false;
	}
	theme.worker = worker;
	return true;
}

bool theme_video_open(const char *path) {
	if (open_theme_video(path))
		return true;
	THEME_LOG("theme: falling back to AvPlayer\n");
	theme_video_close();
	return false;
}

GLuint theme_video_get_frame(float *u, float *v) {
	if (theme.requested) {
		const int output = theme.result.load(std::memory_order_acquire);
		if (output != pending_picture) {
			theme.requested = false;
			if (output >= 0)
				theme.display_slot = output;
			theme.next_decode += theme.frame_interval;
		}
	}
	const uint64_t now = sceKernelGetSystemTimeWide();
	if (!theme.requested && now >= theme.next_decode) {
		if (now - theme.next_decode > 250000)
			theme.next_decode = now;
		theme.requested_slot = (theme.display_slot + 1) % buffer_count;
		theme.result.store(pending_picture, std::memory_order_release);
		theme.requested = sceKernelSignalSema(theme.work, 1) >= 0;
	}
	*u = static_cast<float>(theme.width) / theme.pitch;
	*v = static_cast<float>(theme.height) / theme.padded_height;
	return theme.display_slot < 0 ? 0xDEADBEEF : theme.textures[theme.display_slot];
}
