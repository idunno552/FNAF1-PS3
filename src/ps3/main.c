/*
 * FNaF 1 PS3 frontend bring-up: RSX office-panorama view.
 *
 * 4 screen-space vertices (NDC positions + UVs) drawn as a triangle
 * strip; fragment program samples a 64x64 procedural checker texture
 * in RSX local memory.  Demonstrates the minimum path from
 *   - fill RSX-local texture buffer from PPU,
 *   - cellGcmSetTexture / SetTextureControl / SetTextureFilter /
 *     SetTextureAddress to bind it,
 *   - vertex program with a TEXCOORD0 passthrough,
 *   - fragment program with a sampler2D uniform bound to TEXUNIT0.
 *
 * No matrices, no depth test — the sample is deliberately 2D so
 * texture setup is the only topic.
 */

#include <stdint.h>
#include <errno.h>
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <malloc.h>
#include <stdint.h>
#include <unistd.h>
#include <zlib.h>
#include <png.h>
#include <sys/sys_time.h>
#include <sys/ppu_thread.h>

#include "common/gcm_host_buffer.h"

#include <ppu-lv2.h>
#include <ppu-types.h>
#include <sys/process.h>
#include <sysutil/video.h>
#include <io/pad.h>
#include <cell/gcm.h>
#include <cell/dbgfont.h>
#include <cell/sysutil.h>
#include <rsx/rsx.h>

#include "vpshader_vpo.h"
#include "fpshader_fpo.h"
#include "indexed_fpo.h"
#include "scare_palette.h"
#include "game.h"
#include "game_events.h"
#include "scene_engine.h"
#include "camera_map.h"
#include "monitor_animation.h"
#include "generated_game_text.h"
#include "generated_subtitle_pack.h"
#include "scare_animation.h"
#include "generated_foxy_bounds.h"
#include "audio_backend.h"

SYS_PROCESS_PARAM(1001, 0x100000);

/* Release build: compile out diagnostic messages and their arguments. */
#define RELEASE_LOG(...) ((void)0)

/* FSPI stores raw RGBA, FSPZ/FSP3 store zlib RGBA/RGB, and FSPN stores a
 * lossless PNG after the same 12-byte dimension header. */
static int fspi_header_valid(const unsigned char header[12]) {
	return memcmp(header, "FSPI", 4) == 0 || memcmp(header, "FSPZ", 4) == 0 ||
	       memcmp(header, "FSP3", 4) == 0 || memcmp(header, "FSPN", 4) == 0;
}

static int read_fspi_pixels(FILE *file, const unsigned char header[12],
	                        size_t decoded_size, unsigned char *pixels) {
	if (memcmp(header, "FSPI", 4) == 0)
		return fread(pixels, 1, decoded_size, file) == decoded_size;
	if (memcmp(header, "FSPN", 4) == 0) {
		png_image image;
		memset(&image, 0, sizeof(image));
		image.version = PNG_IMAGE_VERSION;
		if (!png_image_begin_read_from_stdio(&image, file))
			return 0;
		u32 expected_width = (u32)header[4] | ((u32)header[5] << 8);
		u32 expected_height = (u32)header[6] | ((u32)header[7] << 8);
		image.format = PNG_FORMAT_RGBA;
		if (image.width != expected_width || image.height != expected_height ||
		    PNG_IMAGE_SIZE(image) != decoded_size) {
			png_image_free(&image);
			return 0;
		}
		int ok = png_image_finish_read(&image, NULL, pixels, 0, NULL) != 0;
		png_image_free(&image);
		return ok;
	}
	int rgb = memcmp(header, "FSP3", 4) == 0;
	if ((!rgb && memcmp(header, "FSPZ", 4) != 0) || fseek(file, 0, SEEK_END) != 0)
		return 0;
	long end = ftell(file);
	if (end < 12 || fseek(file, 12, SEEK_SET) != 0)
		return 0;
	size_t compressed_size = (size_t)(end - 12);
	unsigned char *compressed = (unsigned char *)malloc(compressed_size);
	if (!compressed || fread(compressed, 1, compressed_size, file) != compressed_size) {
		free(compressed);
		return 0;
	}
	uLongf output_size = rgb ? (uLongf)(decoded_size / 4 * 3) : (uLongf)decoded_size;
	unsigned char *target = pixels;
	if (rgb) target = (unsigned char *)malloc(output_size);
	int rc = target ? uncompress(target, &output_size, compressed, (uLong)compressed_size) : Z_MEM_ERROR;
	free(compressed);
	if (rc == Z_OK && rgb && output_size == decoded_size / 4 * 3) {
		for (size_t i = 0, j = 0; i < decoded_size / 4; ++i) {
			pixels[j++] = target[i * 3]; pixels[j++] = target[i * 3 + 1];
			pixels[j++] = target[i * 3 + 2]; pixels[j++] = 255;
		}
	}
	if (rgb) free(target);
	return rc == Z_OK && output_size == (rgb ? decoded_size / 4 * 3 : decoded_size);
}

/* 1 MB / 32 MB keeps the FIFO wrap rare enough that the known
 * wrap-stutter doesn't hit this sample. */
#define CB_SIZE              0x100000
#define HOST_SIZE            (32 * 1024 * 1024)
#define COLOR_BUFFER_NUM     4
#define MAX_QUEUE_FRAMES     1

#define LABEL_PREPARED_BUFFER_OFFSET   0x41
#define LABEL_BUFFER_STATUS_OFFSET     0x42
#define BUFFER_IDLE                    0
#define BUFFER_BUSY                    1

#define FALLBACK_TEX_W 64
#define FALLBACK_TEX_H 64
enum { SCENE_TEXTURE_COUNT = 512, SCENE_QUAD_COUNT = 52,
	   SCENE_VERTEX_STRIDE = PERSPECTIVE_VERTICES };
enum { SIMULATION_STEP_MS = 20 };
enum { ROOM_TEXTURE_COUNT = 44 };
static const int scene_texture_handles[SCENE_TEXTURE_COUNT] = {
	40, 45, 46, 53, 55, 56, 68, 70, 102, 103, 132, 158,
	27, 28, 29, 30, 88, 89, 91, 92, 93, 94, 95, 96, 97, 98, 99,
	100, 101, 105, 136, 137, 138, 139, 142, 144, 145, 149, 151,
	152, 153, 154, 155, 157
};

typedef struct {
	float pos[2];
	float uv[2];
	float color[4];
} vertex_t;
typedef struct {
	int handle;
	u32 width, height, pitch, offset;
} SceneTexture;
typedef struct {
	int handle;
	u32 width, height, pitch;
	unsigned char *pixels;
	u32 rsx_offset;
	int mapped_main;
} ScareCpuFrame;
typedef struct {
	u32 width, height, pitch;
	u32 *pixels;
} OutageBackground;
typedef struct {
	u32 width, height;
	unsigned char *rgba;
} CustomNightDigit;

enum { SCARE_MAX_WIDTH = 1200, SCARE_MAX_HEIGHT = 540, SCARE_MAX_FRAMES = 32 };
static ScareCpuFrame scare_cpu_frames[SCARE_MAX_FRAMES];
static ScareCpuFrame foxy_cpu_frames[SCARE_MAX_FRAMES];
static ScareCpuFrame foxy_cpu_frame = { .handle = -1 };
static int scare_cpu_frame_count;
static int scare_cpu_killer = -1;
/* GCM maps 32 MiB, with a 1 MiB command buffer at the front. Keep
 * Bonnie in the mapped tail so a Chica preload cannot evict him. */
enum { BONNIE_BYTES = 11 * 960 * 432 * 4 };
static unsigned char *bonnie_bank;
static u32 bonnie_offset;
static ScareCpuFrame bonnie_frames[SCARE_MAX_FRAMES];
static int bonnie_ready;
/* Powered Freddy uses 16 local frames plus 15 in the mapped tail. The
 * latter overlaps Bonnie, so only one of these caches may be live. */
enum { FREDDY_TAIL_BYTES = 15 * 960 * 432 * 4 };
static unsigned char *freddy_tail;
static u32 freddy_offset;
/* One shared bank fits the larger of the two doorway sequences. */
enum { SCARE_BANK_BYTES = 16 * 960 * 432 * 4 };
static unsigned char *scare_bank;
static u32 scare_bank_offset;
static int scare_bank_in_use;
static unsigned char *indexed_host;
static u32 indexed_host_offset, indexed_fp_offset;
static CGprogram indexed_program;
static int indexed_enabled, indexed_ready, indexed_result;
enum { LOAD_INDEXED = 4 };
static sys_ppu_thread_t scare_loader;
static int loading_killer = -1;
static volatile int scare_loader_done;
/* 0 idle, 1 loading, 2 ready, -1 unavailable (single-frame fallback remains). */
static volatile int foxy_cache_status;
static volatile int foxy_cache_loaded;
static unsigned char *foxy_cache_pool;
static sys_ppu_thread_t foxy_cache_thread;
static struct {
	int active, last_frame, draws, skipped, uploads, fallback_loads;
	uint64_t last_draw_us, max_interval_us, slot_wait_us;
} foxy_perf;
static OutageBackground outage_backgrounds[2];
static unsigned char *office_background_backup;
/* Camera backgrounds that did not fit in the startup RSX heap are uploaded
 * into the resident office texture surface on demand. The camera view owns
 * that surface until the monitor is lowered, then the office pixels return. */
static int camera_dynamic_handle = -1;
static int camera_dynamic_active;
static int outage_background_shown;
static int gameover_background_state;
static int gameover_background_shown;
static int ending_background_shown;
static u32 ending_background_width;
static u32 ending_background_height;
static int custom_night_art_active;
static int custom_night_art_state;
static unsigned char *custom_night_art_base;
static unsigned char *custom_night_art_canvas;
static CustomNightDigit custom_night_digits[10];
static int custom_night_values[4] = {-1, -1, -1, -1};
static int custom_night_selection = -1;
static unsigned char *rare_event_rgba;
static size_t rare_event_rgba_capacity;
static int rare_event_rgba_handle = -1;
static u32 rare_event_width, rare_event_height;
static u32 *color_buffer_pixels[COLOR_BUFFER_NUM];
static void *rare_texture_memory;
static u32 rare_texture_offset;
static u32 rare_texture_pitch, rare_texture_width, rare_texture_height;

static u32 display_width, display_height;
static u32 color_pitch, depth_pitch;
static u32 color_offset[COLOR_BUFFER_NUM];
static u32 depth_offset;

static u32 g_local_mem_heap;
static u32 g_local_mem_end;
static void *local_alloc(u32 size) {
	u32 sz = (size + 1023) & ~1023u;
	u32 base = g_local_mem_heap;
	g_local_mem_heap += sz;
	return (void *)(uintptr_t)base;
}
static void *local_align(u32 alignment, u32 size) {
	g_local_mem_heap = (g_local_mem_heap + alignment - 1) & ~(alignment - 1);
	return local_alloc(size);
}

/* CgBinaryProgram blobs produced by rsx-cg-compiler.  We consume them
 * via the cellGcmCg* / cellGcmSet* API so the runtime parses the
 * CgBinary header layout instead of mis-reading our blob through the
 * legacy cgcomp `rsxVertexProgram` struct (the layouts are different
 * — feeding a CgBinaryProgram to rsxLoadVertexProgram crashes the
 * GPU). */
static CGprogram vpo;
static CGprogram fpo;
static void     *vp_ucode, *fp_ucode;
static u32       fp_offset;
static int       position_index;
static int       texcoord_index;
static int       color_index;

static vertex_t *vertex_buffer[COLOR_BUFFER_NUM];
static u32       vertex_buffer_offset[COLOR_BUFFER_NUM];
static u16       quad_vertex_count[SCENE_QUAD_COUNT];
static SceneTexture scene_textures[SCENE_TEXTURE_COUNT];
static int scene_texture_count;
static float viewport_sx = 1.0f, viewport_sy = 1.0f;
static float viewport_fit_sx = 1.0f, viewport_fit_sy = 1.0f;
static int applied_display_mode = -1;
static float office_u0, office_u1 = 1.0f;
static int office_panorama = PANORAMA_STRONG;
enum { CAPTION_TEXTURE_HANDLE = -3001, CAPTION_QUAD_FORCED = 48, CAPTION_QUAD_VOICE = 49 };
static SceneTexture caption_texture;
static unsigned char *caption_pack;
static unsigned char *caption_mask;
static u32 *caption_pixels;
static size_t caption_pack_size;
static unsigned caption_mask_capacity;
static int caption_cached_handle = -1;
static u32      *texture_pixels;
static u32       texture_offset;
static u32       texture_width = FALLBACK_TEX_W;
static u32       texture_height = FALLBACK_TEX_H;
static u32       texture_pitch = FALLBACK_TEX_W * sizeof(u32);
enum { FOXY_TEXTURE_COUNT = 3, FOXY_TEXTURE_WIDTH = 432, FOXY_TEXTURE_HEIGHT = 540,
	   FOXY_TEXTURE_PITCH = FOXY_TEXTURE_WIDTH * sizeof(u32), FOXY_LABEL_BASE = 0x50 };
enum { FOXY_COMPOSITE_HANDLE_BASE = 13000 };
static u32      *scare_texture_pixels[FOXY_TEXTURE_COUNT];
static u32       scare_texture_offset[FOXY_TEXTURE_COUNT];
static int       scare_texture_handle[FOXY_TEXTURE_COUNT] = {-1, -1, -1};
static u32       scare_texture_fence[FOXY_TEXTURE_COUNT];
static u32       scare_fence_serial;
static int       scare_texture_slot = -1;
static int       debug_font_ready;
static char data_root[96] = "/app_home/fnaf1";

/* RPCS3 exposes app_home conveniently when launching a SELF directly. A
 * retail PS3 launching the installed PKG may expose its bundled data through
 * the title's USRDIR instead, so select the root by probing a required asset. */
static void init_data_root(void) {
	static const char *roots[] = {
#if defined(FNAF_PRELOAD_TEST) || defined(FNAF_FRESH_START)
		"/dev_hdd0/game/" FNAF_APP_ID "/USRDIR/fnaf1",
		"/app_home/fnaf1"
#else
		"/app_home/fnaf1",
		"/dev_hdd0/game/" FNAF_APP_ID "/USRDIR/fnaf1"
#endif
	};
	char fallback_root[sizeof(data_root)] = {0};
	for (unsigned i = 0; i < sizeof(roots) / sizeof(roots[0]); ++i) {
		char probe[128];
		snprintf(probe, sizeof(probe), "%s/sprites/0591.rgba", roots[i]);
		FILE *f = fopen(probe, "rb");
		if (!f) continue;
		fclose(f);
		if (!fallback_root[0])
			snprintf(fallback_root, sizeof(fallback_root), "%s", roots[i]);
		/* RPCS3 may expose a stale development /app_home tree while the game
		 * itself was launched from the installed PKG. Prefer the data root
		 * carrying the Foxy overlay revision marker so sprite payloads match
		 * this renderer. */
		snprintf(probe, sizeof(probe), "%s/foxy_sequence_version.txt", roots[i]);
		f = fopen(probe, "rb");
		if (f) {
			char version[32] = {0};
			size_t read = fread(version, 1, sizeof(version) - 1, f);
			fclose(f);
			if (read >= sizeof("foxy-canvas-v18") - 1 &&
			    memcmp(version, "foxy-canvas-v18", sizeof("foxy-canvas-v18") - 1) == 0) {
				snprintf(data_root, sizeof(data_root), "%s", roots[i]);
				RELEASE_LOG("  game data root: %s (Foxy renderer v19, cropped assets v18)\n", data_root);
				return;
			}
		}
	}
	if (fallback_root[0]) {
		snprintf(data_root, sizeof(data_root), "%s", fallback_root);
		RELEASE_LOG("  game data root: %s (legacy data marker absent)\n", data_root);
		return;
	}
	RELEASE_LOG("  game data root unavailable; using %s\n", data_root);
}

static volatile u32 g_buffer_on_display = 0;
static volatile u32 g_buffer_flipped    = 0;
static volatile u32 g_on_flip           = 0;
static u32          g_frame_index       = 0;

static volatile int g_exit_request = 0;

static void on_sysutil_event(uint64_t status, uint64_t param, void *userdata) {
	(void)param; (void)userdata;
	if (status == CELL_SYSUTIL_REQUEST_EXITGAME) g_exit_request = 1;
}

static void on_flip(const u32 head) {
	(void)head;
	u32 v = g_buffer_flipped;
	for (u32 i = g_buffer_on_display; i != v; i = (i + 1) % COLOR_BUFFER_NUM)
		*(volatile u32 *)cellGcmGetLabelAddress(LABEL_BUFFER_STATUS_OFFSET + i) = BUFFER_IDLE;
	g_buffer_on_display = v;
	g_on_flip = 0;
}

static void on_vblank(const u32 head) {
	(void)head;
	u32 data = *(volatile u32 *)cellGcmGetLabelAddress(LABEL_PREPARED_BUFFER_OFFSET);
	u32 buffer_to_flip = data >> 8;
	u32 index_to_flip  = data & 0x7;
	if (g_on_flip == 0 && buffer_to_flip != g_buffer_on_display) {
		g_on_flip = 1;
		if (cellGcmSetFlipImmediate((u8)index_to_flip) != 0) { g_on_flip = 0; return; }
		g_buffer_flipped = buffer_to_flip;
	}
}

static int ppu_too_fast(void) {
	u32 gpu = *(volatile u32 *)cellGcmGetLabelAddress(LABEL_PREPARED_BUFFER_OFFSET) >> 8;
	return (((g_frame_index + COLOR_BUFFER_NUM - gpu) % COLOR_BUFFER_NUM) > MAX_QUEUE_FRAMES);
}

static void set_render_target(CellGcmContextData *ctx, u32 idx) {
	CellGcmSurface sf = {0};
	sf.colorFormat      = GCM_SURFACE_X8R8G8B8;
	sf.colorTarget      = GCM_SURFACE_TARGET_0;
	sf.colorLocation[0] = GCM_LOCATION_RSX;
	sf.colorOffset[0]   = color_offset[idx];
	sf.colorPitch[0]    = color_pitch;
	sf.colorLocation[1] = GCM_LOCATION_RSX;
	sf.colorLocation[2] = GCM_LOCATION_RSX;
	sf.colorLocation[3] = GCM_LOCATION_RSX;
	sf.colorPitch[1]    = 64;
	sf.colorPitch[2]    = 64;
	sf.colorPitch[3]    = 64;
	sf.depthFormat      = GCM_SURFACE_ZETA_Z16;
	sf.depthLocation    = GCM_LOCATION_RSX;
	sf.depthOffset      = depth_offset;
	sf.depthPitch       = depth_pitch;
	sf.type             = GCM_SURFACE_TYPE_LINEAR;
	sf.antiAlias        = GCM_SURFACE_CENTER_1;
	sf.width            = display_width;
	sf.height           = display_height;
	cellGcmSetSurface(ctx, &sf);
}

static void set_draw_env(CellGcmContextData *ctx) {
	cellGcmSetColorMask(ctx,
		GCM_COLOR_MASK_R | GCM_COLOR_MASK_G | GCM_COLOR_MASK_B | GCM_COLOR_MASK_A);
	cellGcmSetColorMaskMrt(ctx, 0);

	float min = 0.0f, max = 1.0f;
	float scale[4]  = { display_width * 0.5f, display_height * -0.5f, (max - min) * 0.5f, 0.0f };
	float offset[4] = { display_width * 0.5f, display_height *  0.5f, (max + min) * 0.5f, 0.0f };
	cellGcmSetViewport(ctx, 0, 0, display_width, display_height, min, max, scale, offset);
	rsxSetScissor(ctx, 0, 0, display_width, display_height);

	cellGcmSetDepthTestEnable(ctx, GCM_FALSE);
	cellGcmSetShadeModel(ctx, GCM_SHADE_MODEL_SMOOTH);
	cellGcmSetCullFaceEnable(ctx, GCM_FALSE);
	cellGcmSetBlendEnable(ctx, GCM_FALSE);
}

static void bind_plane(CellGcmContextData *ctx, u32 width, u32 height,
	                   u32 pitch, u32 offset, u8 location, u8 unit, u8 filter) {
	CellGcmTexture t = {0};
	t.format    = CELL_GCM_TEXTURE_A8R8G8B8
	            | CELL_GCM_TEXTURE_LN
	            | CELL_GCM_TEXTURE_NR;
	t.mipmap    = 1;
	t.dimension = CELL_GCM_TEXTURE_DIMENSION_2;
	t.cubemap   = CELL_GCM_FALSE;
	t.remap     = (CELL_GCM_TEXTURE_REMAP_REMAP <<  8) /* A */
	            | (CELL_GCM_TEXTURE_REMAP_REMAP << 10) /* R */
	            | (CELL_GCM_TEXTURE_REMAP_REMAP << 12) /* G */
	            | (CELL_GCM_TEXTURE_REMAP_REMAP << 14) /* B */
	            | (CELL_GCM_TEXTURE_REMAP_FROM_A << 0)
	            | (CELL_GCM_TEXTURE_REMAP_FROM_R << 2)
	            | (CELL_GCM_TEXTURE_REMAP_FROM_G << 4)
	            | (CELL_GCM_TEXTURE_REMAP_FROM_B << 6);
	t.width     = width;
	t.height    = height;
	t.depth     = 1;
	t.location  = location;
	t.pitch     = pitch;
	t.offset    = offset;

	cellGcmSetTexture(ctx, unit, &t);
	cellGcmSetTextureControl(ctx, unit, CELL_GCM_TRUE,
	                         0, 0, CELL_GCM_TEXTURE_MAX_ANISO_1);
	cellGcmSetTextureFilter(ctx, unit,
	                        0,
	                        filter, filter,
	                        CELL_GCM_TEXTURE_CONVOLUTION_QUINCUNX);
	cellGcmSetTextureAddress(ctx, unit,
	                         CELL_GCM_TEXTURE_CLAMP_TO_EDGE,
	                         CELL_GCM_TEXTURE_CLAMP_TO_EDGE,
	                         CELL_GCM_TEXTURE_CLAMP_TO_EDGE,
	                         CELL_GCM_TEXTURE_UNSIGNED_REMAP_NORMAL,
	                         CELL_GCM_TEXTURE_ZFUNC_LESS,
	                         0);
}

static void bind_texture_desc_at(CellGcmContextData *ctx, u32 width, u32 height,
	                          u32 pitch, u32 offset, u8 location) {
	bind_plane(ctx, width, height, pitch, offset, location, 0, CELL_GCM_TEXTURE_LINEAR);
}

static void bind_texture_desc(CellGcmContextData *ctx, u32 width, u32 height,
	                          u32 pitch, u32 offset) {
	bind_texture_desc_at(ctx, width, height, pitch, offset, CELL_GCM_LOCATION_LOCAL);
}

static void bind_texture(CellGcmContextData *ctx) {
	bind_texture_desc(ctx, texture_width, texture_height, texture_pitch, texture_offset);
}

static void bind_scene_texture(CellGcmContextData *ctx, const SceneTexture *texture) {
	bind_texture_desc(ctx, texture->width, texture->height, texture->pitch, texture->offset);
}

static void set_render_state(CellGcmContextData *ctx) {
	cellGcmSetVertexProgram(ctx, vpo, vp_ucode);

	cellGcmSetVertexDataArray(ctx, position_index, 0, sizeof(vertex_t), 2,
	                          CELL_GCM_VERTEX_F, CELL_GCM_LOCATION_LOCAL,
	                          vertex_buffer_offset[g_frame_index] + offsetof(vertex_t, pos));
	cellGcmSetVertexDataArray(ctx, texcoord_index, 0, sizeof(vertex_t), 2,
	                          CELL_GCM_VERTEX_F, CELL_GCM_LOCATION_LOCAL,
	                          vertex_buffer_offset[g_frame_index] + offsetof(vertex_t, uv));
	cellGcmSetVertexDataArray(ctx, color_index, 0, sizeof(vertex_t), 4,
	                          CELL_GCM_VERTEX_F, CELL_GCM_LOCATION_LOCAL,
	                          vertex_buffer_offset[g_frame_index] + offsetof(vertex_t, color));

	cellGcmSetFragmentProgram(ctx, fpo, fp_offset);
	bind_texture(ctx);
}

static void flip_and_setup_next(CellGcmContextData *ctx) {
	s32 qid = cellGcmSetPrepareFlip(ctx, (u8)g_frame_index);
	while (qid < 0) { usleep(1000); qid = cellGcmSetPrepareFlip(ctx, (u8)g_frame_index); }
	cellGcmSetWriteBackEndLabel(ctx, LABEL_PREPARED_BUFFER_OFFSET,
	                            (g_frame_index << 8) | (u32)qid);
	cellGcmFlush(ctx);
	while (ppu_too_fast()) usleep(3000);

	g_frame_index = (g_frame_index + 1) % COLOR_BUFFER_NUM;
	/* The CPU writes this buffer's vertices before submitting the next draw.
	 * A GPU-side wait cannot protect those writes. Reserve the buffer here. */
	volatile u32 *status = (volatile u32 *)cellGcmGetLabelAddress(
		LABEL_BUFFER_STATUS_OFFSET + g_frame_index);
	while (*status != BUFFER_IDLE) usleep(1000);
	*status = BUFFER_BUSY;
	__sync_synchronize();
	set_draw_env(ctx);
	set_render_state(ctx);
	set_render_target(ctx, g_frame_index);
}

static int configure_output(int mode, int aspect) {
	videoResolution    res;
	videoConfiguration vcfg = {0};
	if (videoGetResolution(mode, &res) != 0 || !res.width || !res.height) return 0;
	vcfg.resolution = mode;
	vcfg.format = VIDEO_BUFFER_FORMAT_XRGB;
	vcfg.pitch = res.width * sizeof(uint32_t);
	vcfg.aspect = aspect;
	if (videoConfigure(0, &vcfg, NULL, 1) != 0) return 0;

	display_width  = res.width;
	display_height = res.height;
	color_pitch    = display_width * sizeof(uint32_t);
	depth_pitch    = display_width * sizeof(uint16_t);

	return 1;
}

static int init_display(void) {
	videoState state;
	if (videoGetState(0, 0, &state) != 0 || state.state != 0) return 0;
	int mode = state.displayMode.resolution;
	if (mode != VIDEO_RESOLUTION_720 &&
	    videoGetResolutionAvailability(0, VIDEO_RESOLUTION_720, VIDEO_ASPECT_AUTO, 0) > 0 &&
	    configure_output(VIDEO_RESOLUTION_720, VIDEO_ASPECT_16_9)) {
		RELEASE_LOG("  Switched from video mode %d to 720p\n", mode);
	} else if (!configure_output(mode, state.displayMode.aspect)) {
		return 0;
	}

	/* Flip only during vertical blank. HSYNC swaps mid-scan and creates the
	 * horizontal tearing visible over the rapidly changing Foxy scare frames. */
	cellGcmSetFlipMode(GCM_FLIP_VSYNC);

	CellGcmConfig cfg;
	cellGcmGetConfiguration(&cfg);
	g_local_mem_heap = (u32)(uintptr_t)cfg.localAddress;
	g_local_mem_end = g_local_mem_heap + cfg.localSize;

	u32 color_size = color_pitch * display_height;
	u32 depth_size = depth_pitch * display_height;
	void *color_base = local_align(64, COLOR_BUFFER_NUM * color_size);
	for (int i = 0; i < COLOR_BUFFER_NUM; i++) {
		void *addr = (void *)((uintptr_t)color_base + (u32)i * color_size);
		color_buffer_pixels[i] = (u32 *)addr;
		cellGcmAddressToOffset(addr, &color_offset[i]);
		cellGcmSetDisplayBuffer((u8)i, color_offset[i],
		                        color_pitch, display_width, display_height);
	}
	void *depth_addr = local_align(64, depth_size);
	cellGcmAddressToOffset(depth_addr, &depth_offset);

	for (int i = 0; i < COLOR_BUFFER_NUM; i++)
		*(volatile u32 *)cellGcmGetLabelAddress(LABEL_BUFFER_STATUS_OFFSET + i) = BUFFER_IDLE;
	*(volatile u32 *)cellGcmGetLabelAddress(LABEL_PREPARED_BUFFER_OFFSET) = (g_buffer_on_display << 8);
	*(volatile u32 *)cellGcmGetLabelAddress(LABEL_BUFFER_STATUS_OFFSET + g_buffer_on_display) = BUFFER_BUSY;
	g_frame_index = (g_buffer_on_display + 1) % COLOR_BUFFER_NUM;

	cellGcmSetVBlankHandler(on_vblank);
	cellGcmSetFlipHandler(on_flip);
	return 1;
}

static void init_shaders(void) {
	u32 vpsize = 0, fpsize = 0;
	vpo = (CGprogram)vpshader_vpo;
	fpo = (CGprogram)fpshader_fpo;

	cellGcmCgInitProgram(vpo);
	cellGcmCgInitProgram(fpo);

	cellGcmCgGetUCode(vpo, &vp_ucode, &vpsize);

	void *fp_ucode_blob;
	cellGcmCgGetUCode(fpo, &fp_ucode_blob, &fpsize);
	fp_ucode = local_align(64, fpsize);
	memcpy(fp_ucode, fp_ucode_blob, fpsize);
	cellGcmAddressToOffset(fp_ucode, &fp_offset);
	indexed_program = (CGprogram)indexed_fpo;
	cellGcmCgInitProgram(indexed_program);
	cellGcmCgGetUCode(indexed_program, &fp_ucode_blob, &fpsize);
	void *indexed_code = local_align(64, fpsize);
	memcpy(indexed_code, fp_ucode_blob, fpsize);
	if (cellGcmAddressToOffset(indexed_code, &indexed_fp_offset)) indexed_program = NULL;

	/* Resolve vertex-attribute indices from the CgBinary parameter
	 * table.  cellGcmCgGetParameterResource returns CG_ATTR0..15 for
	 * vertex inputs; subtract CG_ATTR0 to get the attribute index
	 * the cellGcmSetVertexDataArray binding takes. */
	CGparameter pos = cellGcmCgGetNamedParameter(vpo, "in_position");
	CGparameter tc  = cellGcmCgGetNamedParameter(vpo, "in_texcoord");
	CGparameter color = cellGcmCgGetNamedParameter(vpo, "in_color");
	position_index  = pos ? (int)cellGcmCgGetParameterResource(vpo, pos) - CG_ATTR0 : 0;
	texcoord_index  = tc  ? (int)cellGcmCgGetParameterResource(vpo, tc)  - CG_ATTR0 : 8;
	color_index     = color ? (int)cellGcmCgGetParameterResource(vpo, color) - CG_ATTR0 : 1;
}

static void init_texture(void) {
	/* Load one private, user-prepared office image from RPCS3 app_home.
	 * FSPI dimensions are little-endian; pixel bytes are RGBA. GCM's
	 * A8R8G8B8 texture memory is written as ARGB words on the BE PPU. */
	char office_path[128];
	snprintf(office_path, sizeof(office_path), "%s/sprites/0591.rgba", data_root);
	FILE *f = fopen(office_path, "rb");
	if (f) {
		unsigned char header[12];
		if (fread(header, 1, sizeof(header), f) == sizeof(header) &&
		    fspi_header_valid(header)) {
			u32 w = (u32)header[4] | ((u32)header[5] << 8);
			u32 h = (u32)header[6] | ((u32)header[7] << 8);
			if (w && h && w <= 4096 && h <= 2048) {
				u32 pitch = (w * 4 + 63) & ~63u;
				size_t source_size = (size_t)w * h * 4;
				unsigned char *rgba = (unsigned char *)malloc(source_size);
				if (rgba && read_fspi_pixels(f, header, source_size, rgba)) {
					texture_width = w;
					texture_height = h;
					texture_pitch = pitch;
					texture_pixels = (u32 *)local_align(128, pitch * h);
					for (u32 y = 0; y < h; ++y) {
						u32 *dst = (u32 *)((unsigned char *)texture_pixels + y * pitch);
						for (u32 x = 0; x < w; ++x) {
							const unsigned char *src = rgba + ((size_t)y * w + x) * 4;
							dst[x] = ((u32)src[3] << 24) | ((u32)src[0] << 16) |
							         ((u32)src[1] << 8) | src[2];
						}
					}
					RELEASE_LOG("  loaded prepared office image %ux%u\n", w, h);
				} else {
					RELEASE_LOG("  prepared image read failed; using checker fallback\n");
				}
				free(rgba);
			}
		}
		fclose(f);
	}
	if (!texture_pixels) {
		RELEASE_LOG("  prepared image missing; using checker fallback\n");
		texture_pixels = (u32 *)local_align(128, FALLBACK_TEX_W * FALLBACK_TEX_H * sizeof(u32));
		for (int y = 0; y < FALLBACK_TEX_H; y++)
			for (int x = 0; x < FALLBACK_TEX_W; x++) {
				int on = ((x >> 3) ^ (y >> 3)) & 1;
				texture_pixels[y * FALLBACK_TEX_W + x] = on ? 0xff20b0c0u : 0xffe0a040u;
			}
	}
	cellGcmAddressToOffset(texture_pixels, &texture_offset);
}

static int init_scare_texture(void) {
	/* Foxy frames have a fixed size. Alternate addresses so an upload never
	 * changes the texture used by the immediately preceding draw. */
	u32 bytes = FOXY_TEXTURE_PITCH * FOXY_TEXTURE_HEIGHT;
	const u32 runtime_reserve = 24u * 1024u * 1024u;
	if (g_local_mem_heap > g_local_mem_end ||
	    bytes * FOXY_TEXTURE_COUNT > g_local_mem_end - g_local_mem_heap ||
	    g_local_mem_end - g_local_mem_heap - bytes * FOXY_TEXTURE_COUNT < runtime_reserve) {
		RELEASE_LOG("  scare texture unavailable: RSX memory budget\n");
		return -1;
	}
	for (int i = 0; i < FOXY_TEXTURE_COUNT; ++i) {
		scare_texture_pixels[i] = (u32 *)local_align(128, bytes);
		memset(scare_texture_pixels[i], 0, bytes);
		*(volatile u32 *)cellGcmGetLabelAddress(FOXY_LABEL_BASE + i) = 0;
		if (cellGcmAddressToOffset(scare_texture_pixels[i], &scare_texture_offset[i]) != 0)
			return -1;
	}
	return 0;
}

static int init_rare_texture(void) {
	return 0;
}

/* Several converted sprite IDs are byte-identical copies of another asset.
 * The PKG keeps only one copy; resolve those aliases before opening files. */
static int canonical_sprite_handle(int handle) {
	if (handle >= 8266 && handle <= 8290)
		return handle - 265; /* Compact Foxy sequence copies 8266..8290 -> 8001..8025. */
	switch (handle) {
	case 202: case 203: return 21;
	case 191: case 194: case 195: case 196: return 190;
	case 198: case 199: return 197;
	case 9298: return 298;
	case 9299: return 299;
	case 9388: return 388;
	case 9389: return 389;
	case 9390: return 390;
	case 9391: return 391;
	case 9393: return 393;
	default: return handle;
	}
}

static int load_scene_texture_variant_scaled(SceneTexture *texture, int handle, int key,
							     int alpha_scale, u32 max_width, u32 max_height) {
	char path[96];
	const char *directory = (handle >= 8265 && handle <= 8297) ||
	                        (handle >= 9000 && handle <= 9999) ? "sprites" :
	                        handle >= 7000 ? "ui" : "sprites";
	int file_handle = !strcmp(directory, "sprites") ? canonical_sprite_handle(handle) : handle;
	snprintf(path, sizeof(path), "%s/%s/%04d.rgba", data_root, directory, file_handle);
	FILE *f = fopen(path, "rb");
	if (!f) {
		RELEASE_LOG("  scene image %04d missing\n", handle);
		return -1;
	}
	unsigned char header[12];
	if (fread(header, 1, sizeof(header), f) != sizeof(header) || !fspi_header_valid(header)) {
		fclose(f);
		return -1;
	}
	u32 width = (u32)header[4] | ((u32)header[5] << 8);
	u32 height = (u32)header[6] | ((u32)header[7] << 8);
	if (!width || !height || width > 4096 || height > 2048) {
		fclose(f);
		return -1;
	}
	size_t source_bytes = (size_t)width * height * 4;
	unsigned char *rgba = (unsigned char *)malloc(source_bytes);
	if (!rgba || !read_fspi_pixels(f, header, source_bytes, rgba)) {
		free(rgba);
		fclose(f);
		return -1;
	}
	fclose(f);
	u32 source_width = width, source_height = height;
	if (max_width && max_height &&
	    (width > max_width || height > max_height)) {
		double scale_x = (double)max_width / width;
		double scale_y = (double)max_height / height;
		double scale = scale_x < scale_y ? scale_x : scale_y;
		width = (u32)(width * scale);
		height = (u32)(height * scale);
		if (!width) width = 1;
		if (!height) height = 1;
	}
	u32 pitch = (width * 4 + 63) & ~63u;
	/* Leave room in RSX local memory for the display buffers and runtime
	 * scratch surfaces. RPCS3 can mask overruns here; a real RSX can hang. */
	u32 allocation = (pitch * height + 1023u) & ~1023u;
	/* At 720p the smaller display buffers leave room for a reusable bank
	 * plus the geometry, captions and debug font allocated after the scene. */
	const u32 runtime_reserve = (display_height == 720 ? 36u : 24u) * 1024u * 1024u;
	if (g_local_mem_heap > g_local_mem_end ||
	    allocation > g_local_mem_end - g_local_mem_heap ||
	    g_local_mem_end - g_local_mem_heap - allocation < runtime_reserve) {
		free(rgba);
		RELEASE_LOG("  scene texture %04d skipped: RSX memory budget\n", handle);
		return -1;
	}
	unsigned char *argb = (unsigned char *)local_align(128, pitch * height);
	for (u32 y = 0; y < height; ++y) {
		u32 *dst = (u32 *)(argb + y * pitch);
		for (u32 x = 0; x < width; ++x) {
			u32 sx = (u32)((uint64_t)x * source_width / width);
			u32 sy = (u32)((uint64_t)y * source_height / height);
			const unsigned char *src = rgba + ((size_t)sy * source_width + sx) * 4;
			u32 alpha = ((u32)src[3] * (u32)alpha_scale) / 255;
			dst[x] = (alpha << 24) | ((u32)src[0] << 16) |
			         ((u32)src[1] << 8) | src[2];
		}
	}
	free(rgba);
	texture->handle = key;
	texture->width = width;
	texture->height = height;
	texture->pitch = pitch;
	cellGcmAddressToOffset(argb, &texture->offset);
	return 0;
}

static int load_scene_texture_variant(SceneTexture *texture, int handle, int key, int alpha_scale) {
	return load_scene_texture_variant_scaled(texture, handle, key, alpha_scale, 0, 0);
}

static int load_scene_texture(SceneTexture *texture, int handle) {
	return load_scene_texture_variant(texture, handle, handle, 255);
}

static void preload_scene_texture(int handle) {
	for (int i = 0; i < scene_texture_count; ++i)
		if (scene_textures[i].handle == handle)
			return;
	if (scene_texture_count >= SCENE_TEXTURE_COUNT) {
		RELEASE_LOG("  scene texture capacity reached before %04d\n", handle);
		return;
	}
	int slot = scene_texture_count++;
	if (load_scene_texture(&scene_textures[slot], handle))
		RELEASE_LOG("  scene texture %04d unavailable\n", handle);
}

/* Rare hallucination and Golden Freddy art share one RSX scratch texture.
 * Keeping one reusable surface avoids allocating several megabytes on a
 * Select-triggered event, which can exhaust the frontend's remaining heap. */
static int load_rare_event_cpu_image(int handle, u32 *width_out, u32 *height_out) {
	if (rare_event_rgba_handle == handle && rare_event_rgba) {
		*width_out = rare_event_width;
		*height_out = rare_event_height;
		return 1;
	}
	char path[96];
	snprintf(path, sizeof(path), "%s/sprites/%04d.rgba", data_root,
	         canonical_sprite_handle(handle));
	FILE *f = fopen(path, "rb");
	unsigned char header[12];
	if (!f || fread(header, 1, sizeof(header), f) != sizeof(header) ||
	    !fspi_header_valid(header)) {
		if (f) fclose(f);
		return 0;
	}
	u32 width = (u32)header[4] | ((u32)header[5] << 8);
	u32 height = (u32)header[6] | ((u32)header[7] << 8);
	if (!width || !height || width > 2048 || height > 2048) {
		fclose(f);
		return 0;
	}
	size_t bytes = (size_t)width * height * 4;
	if (bytes > rare_event_rgba_capacity) {
		unsigned char *replacement = (unsigned char *)realloc(rare_event_rgba, bytes);
		if (!replacement) {
			fclose(f);
			return 0;
		}
		rare_event_rgba = replacement;
		rare_event_rgba_capacity = bytes;
	}
	if (!read_fspi_pixels(f, header, bytes, rare_event_rgba)) {
		fclose(f);
		return 0;
	}
	fclose(f);
	rare_event_rgba_handle = handle;
	rare_event_width = width;
	rare_event_height = height;
	*width_out = width;
	*height_out = height;
	return 1;
}

static void init_scene_textures(void) {
	int loaded = 0;
	/* Monitor lift/lower frames and the desk toys are visible in the first
	 * seconds of gameplay. Reserve their RSX entries before the title art, which
	 * otherwise consumes the bump heap and leaves these assets unavailable. */
	for (int frame = 0; frame < scene_art_count(69, 0); ++frame) {
		int handle = scene_art(69, 0, frame), known = 0;
		for (int i = 0; i < scene_texture_count; ++i)
			known |= scene_textures[i].handle == handle;
		if (!known && scene_texture_count < SCENE_TEXTURE_COUNT) {
			int slot = scene_texture_count++;
			if (load_scene_texture_variant_scaled(&scene_textures[slot], handle, handle, 255, 1280, 720))
				RELEASE_LOG("  priority monitor frame %04d unavailable\n", handle);
			else
				++loaded;
		}
	}
	static const int priority_plush_objects[] = {139, 140, 141, 163};
	for (unsigned i = 0; i < sizeof(priority_plush_objects) / sizeof(priority_plush_objects[0]); ++i) {
		for (int animation = 0; animation <= 12; animation += 12) {
			int handle = scene_art(priority_plush_objects[i], animation, 0), known = 0;
			for (int j = 0; j < scene_texture_count; ++j)
				known |= scene_textures[j].handle == handle;
			if (!known && scene_texture_count < SCENE_TEXTURE_COUNT) {
				int slot = scene_texture_count++;
				if (load_scene_texture(&scene_textures[slot], handle))
					RELEASE_LOG("  priority desk plush image %04d unavailable\n", handle);
				else
					++loaded;
			}
		}
	}
	/* Android keeps the desk fan as a live three-frame object behind KYSO.
	 * Reserve its tiny animation before optional title/camera art can exhaust RSX. */
	for (int frame = 0; frame < scene_art_count(59, 0); ++frame)
		preload_scene_texture(scene_art(59, 0, frame));
	/* East Hall and East Hall Corner use several animations depending on
	 * occupants and flicker. Prefer the full source resolution. */
	static const int east_hall_animations[] = {25, 67, 68, 63, 39, 45, 23, 69, 70, 71, 72, 64, 38, 56, 57};
	for (unsigned i = 0; i < sizeof(east_hall_animations) / sizeof(east_hall_animations[0]); ++i) {
		int handle = scene_art(51, east_hall_animations[i], 0), known = 0;
		for (int j = 0; j < scene_texture_count; ++j)
			known |= scene_textures[j].handle == handle && scene_textures[j].offset;
		if (handle < 0 || known || scene_texture_count >= SCENE_TEXTURE_COUNT) continue;
		int slot = scene_texture_count++;
		if (load_scene_texture(&scene_textures[slot], handle) &&
		    load_scene_texture_variant_scaled(&scene_textures[slot], handle, handle, 255, 800, 360))
			RELEASE_LOG("  East Hall feed %04d unavailable\n", handle);
		else ++loaded;
	}
	/* CAM 2A (Foxy's hall) and Foxy's run sprites are required by the Select
	 * test shortcut. Keep them ahead of optional title/camera art in the RSX
	 * bump allocator. The run sprites use private cache keys, but load from the
	 * source image handles in the user's prepared asset set. */
	preload_scene_texture(scene_art(51, 13, 0));
	for (int frame = 0; frame < scene_art_count(51, 51); ++frame) {
		int source_handle = scene_art(51, 51, frame), key = 8000 + source_handle, known = 0;
		for (int i = 0; i < scene_texture_count; ++i)
			known |= scene_textures[i].handle == key;
		if (!known && scene_texture_count < SCENE_TEXTURE_COUNT) {
			int slot = scene_texture_count++;
			if (load_scene_texture_variant_scaled(&scene_textures[slot], source_handle,
			                                      key, 255, 640, 360))
				RELEASE_LOG("  priority Foxy run frame %04d unavailable\n", source_handle);
			else
				++loaded;
		}
	}
	/* Spend the resident RSX budget on the title first. This ensures the menu
	 * remains present; core gameplay art has already been reserved above. */
	static const int priority_title_objects[] = {10, 11, 12, 13, 14, 17, 18, 20, 21, 22,
	                                            23, 24, 32, 33, 34, 36, 37};
	for (unsigned o = 0; o < sizeof(priority_title_objects) / sizeof(priority_title_objects[0]); ++o) {
		int object = priority_title_objects[o];
		int max_animation = object == 10 ? 14 : 0;
		for (int animation = 0; animation <= max_animation; ++animation) {
			if (object == 10 && animation > 0 && animation < 12) continue;
			for (int frame = 0; frame < scene_art_count(object, animation); ++frame) {
				int handle = scene_art(object, animation, frame), known = 0;
				for (int i = 0; i < scene_texture_count; ++i)
					known |= scene_textures[i].handle == handle;
				if (!known && scene_texture_count < SCENE_TEXTURE_COUNT) {
					int slot = scene_texture_count++;
					if (!load_scene_texture(&scene_textures[slot], handle)) ++loaded;
				}
			}
		}
	}
	/* Essential screens and gameplay HUD must not be left behind optional
	 * camera feeds, static variants, or ambient animation frames. */
	preload_scene_texture(scene_art(0, 0, 0)); /* warning */
	static const int priority_hud_images[] = {
		52, 81, 82, 84, 85, 86, 87, 123, 128, 146,
		212, 213, 214, 455, 456, 204, 120,
		249, 252, 253, 254, 255, 256, 257, 258, 259, 260,
		589, 588, 595, 596, 597, 598, 599, 600, 601, 602
	};
	for (unsigned i = 0; i < sizeof(priority_hud_images) / sizeof(priority_hud_images[0]); ++i)
		preload_scene_texture(priority_hud_images[i]);
	static const int priority_hud_objects[] = {89, 88, 106, 115, 113, 119, 50, 74, 87, 86, 130};
	for (unsigned i = 0; i < sizeof(priority_hud_objects) / sizeof(priority_hud_objects[0]); ++i)
		preload_scene_texture(scene_art(priority_hud_objects[i], 0, 0));
	/* Radar cheat markers are four distinct character sprites, not the static
	 * camera-map icons; keep them resident before warming camera feeds. */
	for (int actor = 0; actor < 4; ++actor)
		preload_scene_texture(scene_art(136, 12 + actor, 0));
	/* The monitor's camera selector is a core control: load every room-node
	 * button and label before optional full-screen camera feeds and static. */
	for (int camera = 0; camera < 11; ++camera) {
		int object = camera_map[camera].object;
		for (int frame = 0; frame < scene_art_count(object, 12); ++frame)
			preload_scene_texture(scene_art(object, 12, frame));
	}
	for (int frame = 0; frame < scene_art_count(87, 0); ++frame)
		preload_scene_texture(scene_art(87, 0, frame));
	for (int animation = 12; animation <= 21; ++animation)
		preload_scene_texture(scene_art(87, animation, 0));
	int priority_camera_ui[] = {scene_art(50, 0, 0), scene_art(74, 0, 0),
	                            scene_art(86, 0, 0), scene_art(130, 0, 0)};
	for (unsigned i = 0; i < sizeof(priority_camera_ui) / sizeof(priority_camera_ui[0]); ++i)
		preload_scene_texture(priority_camera_ui[i]);
	/* Cam 2B's source rule resolves to camera animation 13 / sprite 0305.
	 * Reserve the feed and compact static overlays before optional menus and
	 * ambient feeds use the remaining RSX local memory. */
	preload_scene_texture(scene_art(51, 13, 0));
	for (int frame = 0; frame < scene_art_count(9, 0); ++frame) {
		int handle = scene_art(9, 0, frame), key = -1000 - handle, known = 0;
		for (int i = 0; i < scene_texture_count; ++i)
			known |= scene_textures[i].handle == key;
		if (!known && scene_texture_count < SCENE_TEXTURE_COUNT) {
			int slot = scene_texture_count++;
			if (load_scene_texture_variant_scaled(&scene_textures[slot], handle, key, 36, 480, 270))
				RELEASE_LOG("  camera static image %04d unavailable\n", handle);
			else
				++loaded;
		}
	}
	/* Options and unlocks are reachable directly from the title. Reserve their
	 * panels, toggles, labels, and Back controls before camera/gameplay extras. */
	static const int priority_menu_objects[] = {
		194, 202, 211, 212, 213, 221, 222, 223, 232, 233, 234,
		235, 236, 237, 244, 245, 246, 247
	};
	for (unsigned i = 0; i < sizeof(priority_menu_objects) / sizeof(priority_menu_objects[0]); ++i) {
		int object = priority_menu_objects[i];
		for (int frame = 0; frame < scene_art_count(object, 0); ++frame)
			preload_scene_texture(scene_art(object, 0, frame));
		if (object == 244 || object == 245 || object == 246)
			for (int frame = 0; frame < scene_art_count(object, 11); ++frame)
				preload_scene_texture(scene_art(object, 11, frame));
	}
	for (int handle = 7000; handle <= 7046; ++handle)
		preload_scene_texture(handle);
	for (int handle = 7050; handle <= 7058; ++handle)
		preload_scene_texture(handle);
	/* Keep the night-transition / win / loading art available without waiting
	 * for the larger camera and title animation sets. */
	preload_scene_texture(574);
	preload_scene_texture(194);
	preload_scene_texture(scene_art(45, 0, 0));
	preload_scene_texture(471);
	for (int night = 1; night <= 7; ++night) {
		int animation = night == 1 ? 0 : night + 10;
		preload_scene_texture(scene_art(46, animation, 0));
	}
	for (int frame = 0; frame < scene_art_count(9, 0); ++frame) {
		int handle = scene_art(9, 0, frame), known = 0;
		for (int i = 0; i < scene_texture_count; ++i)
			known |= scene_textures[i].handle == handle;
		if (!known && scene_texture_count < SCENE_TEXTURE_COUNT) {
			int slot = scene_texture_count++;
			if (!load_scene_texture(&scene_textures[slot], handle)) ++loaded;
		}
	}
	for (int i = 0; i < ROOM_TEXTURE_COUNT; ++i) {
		int slot = scene_texture_count++;
		if (load_scene_texture(&scene_textures[slot], scene_texture_handles[i]))
			RELEASE_LOG("  scene layer %04d unavailable\n", scene_texture_handles[i]);
		else
			++loaded;
	}
	/* Warm every camera background and map icon used by the current native
	 * scene so changing cameras never performs a large blocking file read. */
	for (int animation = 0; animation <= 75; ++animation) {
		if (animation == 1 || animation == 2 || animation == 3 || animation == 4 ||
		    animation == 5 || animation == 6 || animation == 7 || animation == 8 ||
		    animation == 9 || animation == 10 || animation == 11)
			continue;
		int handle = scene_art(51, animation, 0), known = 0;
		for (int i = 0; i < scene_texture_count; ++i)
			known |= scene_textures[i].handle == handle;
		if (!known && scene_texture_count < SCENE_TEXTURE_COUNT) {
			int slot = scene_texture_count++;
			if (load_scene_texture(&scene_textures[slot], handle))
				RELEASE_LOG("  camera image %04d unavailable\n", handle);
			else
				++loaded;
		}
	}
	/* Keep every Foxy run frame, but use 320px private copies to limit startup
	 * RSX memory. The original first frame is already loaded with camera art. */
	for (int frame = 0; frame < scene_art_count(51, 51); ++frame) {
		int source_handle = scene_art(51, 51, frame);
		if (source_handle > 265)
			preload_scene_texture(8000 + source_handle);
	}
	preload_scene_texture(350);
	preload_scene_texture(351);
	preload_scene_texture(352);
	for (int object = 75; object <= 85; ++object) {
		int animations[] = {0, 12};
		for (int a = 0; a < 2; ++a) {
			int handle = scene_art(object, animations[a], 0), known = 0;
			for (int i = 0; i < scene_texture_count; ++i)
				known |= scene_textures[i].handle == handle;
			if (!known && scene_texture_count < SCENE_TEXTURE_COUNT) {
				int slot = scene_texture_count++;
				if (load_scene_texture(&scene_textures[slot], handle))
					RELEASE_LOG("  camera map image %04d unavailable\n", handle);
				else
					++loaded;
			}
		}
	}
	int camera_ui[][2] = {{50, 0}, {74, 0}, {87, 0}};
	for (int i = 0; i < 3 + 10; ++i) {
		int object = i < 3 ? camera_ui[i][0] : 87;
		int animation = i < 3 ? camera_ui[i][1] : 12 + (i - 3);
		int handle = scene_art(object, animation, 0), known = 0;
		for (int j = 0; j < scene_texture_count; ++j)
			known |= scene_textures[j].handle == handle;
		if (!known && scene_texture_count < SCENE_TEXTURE_COUNT) {
			int slot = scene_texture_count++;
			if (load_scene_texture(&scene_textures[slot], handle))
				RELEASE_LOG("  camera UI image %04d unavailable\n", handle);
			else
				++loaded;
		}
	}
	for (int frame = 0; frame < scene_art_count(69, 0); ++frame) {
		int handle = scene_art(69, 0, frame), known = 0;
		for (int i = 0; i < scene_texture_count; ++i)
			known |= scene_textures[i].handle == handle;
		if (!known && scene_texture_count < SCENE_TEXTURE_COUNT) {
			int slot = scene_texture_count++;
			if (load_scene_texture(&scene_textures[slot], handle))
				RELEASE_LOG("  monitor animation image %04d unavailable\n", handle);
			else
				++loaded;
		}
	}
	/* Prepared title-string images are generated privately from the user's
	 * APK by the reference asset tool and installed under /app_home/fnaf1/ui. */
	for (int handle = 7000; handle <= 7046; ++handle) {
		int known = 0;
		for (int i = 0; i < scene_texture_count; ++i)
			known |= scene_textures[i].handle == handle;
		if (!known && scene_texture_count < SCENE_TEXTURE_COUNT) {
			int slot = scene_texture_count++;
			if (!load_scene_texture(&scene_textures[slot], handle)) ++loaded;
		}
	}
	/* Keep supersampled title copies on separate IDs so older frontends keep
	 * using the original-size strings at 7000-7008. */
	for (int handle = 7050; handle <= 7058; ++handle) {
		int known = 0;
		for (int i = 0; i < scene_texture_count; ++i)
			known |= scene_textures[i].handle == handle;
		if (!known && scene_texture_count < SCENE_TEXTURE_COUNT) {
			int slot = scene_texture_count++;
			if (!load_scene_texture(&scene_textures[slot], handle)) ++loaded;
		}
	}
	/* Start-of-night screens use the Android newspaper, fade layer, clock,
	 * night label, and flash frames rather than the office placeholder. */
	preload_scene_texture(scene_art(0, 0, 0));
	preload_scene_texture(574);
	preload_scene_texture(194);
	preload_scene_texture(scene_art(45, 0, 0));
	/* The small "Game Over" label overlays the dedicated death-screen image. */
	preload_scene_texture(471);
	/* Power-out frames are streamed from their prepared CPU-side cache during
	 * the scare. Keeping all 21 copies resident consumes scarce RSX memory and
	 * left too little room for the debug font's own RSX buffers at startup. */
	for (int night = 1; night <= 7; ++night) {
		int animation = night == 1 ? 0 : night + 10;
		preload_scene_texture(scene_art(46, animation, 0));
	}
	for (int frame = 0; frame < scene_art_count(44, 0); ++frame)
		preload_scene_texture(scene_art(44, 0, frame));
	static const int menu_objects[] = {194, 202, 211, 212, 213, 221, 222, 223, 232, 233, 234,
	                                  235, 236, 237, 244, 245, 246, 247};
	for (unsigned o = 0; o < sizeof(menu_objects) / sizeof(menu_objects[0]); ++o) {
		int object = menu_objects[o];
		for (int frame = 0; frame < scene_art_count(object, 0); ++frame) {
			int handle = scene_art(object, 0, frame), known = 0;
			for (int i = 0; i < scene_texture_count; ++i)
				known |= scene_textures[i].handle == handle;
			if (!known && scene_texture_count < SCENE_TEXTURE_COUNT) {
				int slot = scene_texture_count++;
				if (!load_scene_texture(&scene_textures[slot], handle)) ++loaded;
			}
		}
		if (object == 244 || object == 245 || object == 246) {
			for (int frame = 0; frame < scene_art_count(object, 11); ++frame) {
				int handle = scene_art(object, 11, frame), known = 0;
				for (int i = 0; i < scene_texture_count; ++i)
					known |= scene_textures[i].handle == handle;
				if (!known && scene_texture_count < SCENE_TEXTURE_COUNT) {
					int slot = scene_texture_count++;
					if (!load_scene_texture(&scene_textures[slot], handle)) ++loaded;
				}
			}
		}
	}
	static const int hud_images[] = {
		52, 81, 82, 84, 85, 86, 87, 123, 128, 146,
		249, 252, 253, 254, 255, 256, 257, 258, 259, 260,
		589, 588, 595, 596, 597, 598, 599, 600, 601, 602,
		212, 213, 214, 456, 455, 204
	};
	static const int hud_objects[] = {89, 88, 106, 115, 113, 119};
	for (unsigned h = 0; h < sizeof(hud_images) / sizeof(hud_images[0]) +
	                        sizeof(hud_objects) / sizeof(hud_objects[0]); ++h) {
		int handle = h < sizeof(hud_images) / sizeof(hud_images[0])
		                 ? hud_images[h]
		                 : scene_art(hud_objects[h - sizeof(hud_images) / sizeof(hud_images[0])], 0, 0);
		int known = 0;
		for (int i = 0; i < scene_texture_count; ++i)
			known |= scene_textures[i].handle == handle;
		if (!known && scene_texture_count < SCENE_TEXTURE_COUNT) {
			int slot = scene_texture_count++;
			if (load_scene_texture(&scene_textures[slot], handle))
				RELEASE_LOG("  HUD image %04d unavailable\n", handle);
			else
				++loaded;
		}
	}
	/* Tablet overlays and animated map sprites, matching the reference Vita
	 * renderer's resident set. */
	for (int object = 53; object <= 53; ++object) {
		for (int frame = 0; frame < scene_art_count(object, 0); ++frame) {
			int handle = scene_art(object, 0, frame), known = 0;
			for (int i = 0; i < scene_texture_count; ++i)
				known |= scene_textures[i].handle == handle;
			if (!known && scene_texture_count < SCENE_TEXTURE_COUNT) {
				int slot = scene_texture_count++;
				if (!load_scene_texture(&scene_textures[slot], handle)) ++loaded;
			}
		}
	}
	int overlay_handles[] = {120, scene_art(86, 0, 0)};
	for (unsigned h = 0; h < sizeof(overlay_handles) / sizeof(overlay_handles[0]); ++h) {
		int handle = overlay_handles[h], known = 0;
		for (int i = 0; i < scene_texture_count; ++i)
			known |= scene_textures[i].handle == handle;
		if (!known && scene_texture_count < SCENE_TEXTURE_COUNT) {
			int slot = scene_texture_count++;
			if (!load_scene_texture(&scene_textures[slot], handle)) ++loaded;
		}
	}
	for (int object = 130; object <= 130; ++object) {
		for (int frame = 0; frame < scene_art_count(object, 0); ++frame) {
			int handle = scene_art(object, 0, frame), known = 0;
			for (int i = 0; i < scene_texture_count; ++i)
				known |= scene_textures[i].handle == handle;
			if (!known && scene_texture_count < SCENE_TEXTURE_COUNT) {
				int slot = scene_texture_count++;
				if (!load_scene_texture(&scene_textures[slot], handle)) ++loaded;
			}
		}
	}
	for (int camera = 0; camera < 11; ++camera) {
		int object = camera_map[camera].object;
		for (int frame = 0; frame < scene_art_count(object, 12); ++frame) {
			int handle = scene_art(object, 12, frame), known = 0;
			for (int i = 0; i < scene_texture_count; ++i)
				known |= scene_textures[i].handle == handle;
			if (!known && scene_texture_count < SCENE_TEXTURE_COUNT) {
				int slot = scene_texture_count++;
				if (!load_scene_texture(&scene_textures[slot], handle)) ++loaded;
			}
		}
	}
	for (int animation = 12; animation <= 15; ++animation) {
		for (int frame = 0; frame < scene_art_count(136, animation); ++frame) {
			int handle = scene_art(136, animation, frame), known = 0;
			for (int i = 0; i < scene_texture_count; ++i)
				known |= scene_textures[i].handle == handle;
			if (!known && scene_texture_count < SCENE_TEXTURE_COUNT) {
				int slot = scene_texture_count++;
				if (!load_scene_texture(&scene_textures[slot], handle)) ++loaded;
			}
		}
	}
	/* Small desk toys: normal office sprites and their dark power-out variants. */
	static const int plush_objects[] = {139, 140, 141, 163};
	for (unsigned i = 0; i < sizeof(plush_objects) / sizeof(plush_objects[0]); ++i) {
		for (int animation = 0; animation <= 12; animation += 12) {
			int handle = scene_art(plush_objects[i], animation, 0), known = 0;
			for (int j = 0; j < scene_texture_count; ++j)
				known |= scene_textures[j].handle == handle;
			if (!known && scene_texture_count < SCENE_TEXTURE_COUNT) {
				int slot = scene_texture_count++;
				if (load_scene_texture(&scene_textures[slot], handle))
					RELEASE_LOG("  desk plush image %04d unavailable\n", handle);
				else
					++loaded;
			}
		}
	}
	/* The rare-event sprites are loaded only when their event first occurs so
	 * the several full-screen hallucination images do not consume RSX memory
	 * during startup. */
	/* Main title screen artwork (scene 3). */
	static const int title_objects[] = {9, 10, 11, 12, 13, 14, 17, 18, 20, 21, 22,
	                                   23, 24, 32, 33, 34, 36, 37};
	for (unsigned o = 0; o < sizeof(title_objects) / sizeof(title_objects[0]); ++o) {
		int object = title_objects[o];
		int max_animation = object == 10 ? 14 : 0;
		for (int animation = 0; animation <= max_animation; ++animation) {
			if (object == 10 && animation > 0 && animation < 12) continue;
			for (int frame = 0; frame < scene_art_count(object, animation); ++frame) {
				int handle = scene_art(object, animation, frame), known = 0;
				for (int i = 0; i < scene_texture_count; ++i)
					known |= scene_textures[i].handle == handle;
				if (!known && scene_texture_count < SCENE_TEXTURE_COUNT) {
					int slot = scene_texture_count++;
					if (!load_scene_texture(&scene_textures[slot], handle)) ++loaded;
				}
			}
		}
	}
	/* Title static texture frames. Their per-frame alpha is set by the title
	 * renderer to match the source's independently varying opacity. */
	for (int frame = 0; frame < scene_art_count(9, 0); ++frame) {
		int handle = scene_art(9, 0, frame), known = 0;
		for (int i = 0; i < scene_texture_count; ++i)
			known |= scene_textures[i].handle == handle;
		if (!known && scene_texture_count < SCENE_TEXTURE_COUNT) {
			int slot = scene_texture_count++;
			if (!load_scene_texture(&scene_textures[slot], handle)) ++loaded;
		}
	}
	RELEASE_LOG("  scene layers loaded: %d/%d slots=%d\n", loaded, scene_texture_count, SCENE_TEXTURE_COUNT);
}

static void write_quad(vertex_t *v, float x0, float y0, float x1, float y1, float alpha) {
	float px[4] = {viewport_sx * (x0 * (2.0f / 960.0f) - 1.0f),
	               viewport_sx * (x1 * (2.0f / 960.0f) - 1.0f),
	               viewport_sx * (x0 * (2.0f / 960.0f) - 1.0f),
	               viewport_sx * (x1 * (2.0f / 960.0f) - 1.0f)};
	float py[4] = {viewport_sy * (1.0f - y0 * (2.0f / 540.0f)),
	               viewport_sy * (1.0f - y0 * (2.0f / 540.0f)),
	               viewport_sy * (1.0f - y1 * (2.0f / 540.0f)),
	               viewport_sy * (1.0f - y1 * (2.0f / 540.0f))};
	float uv[4][2] = {{0.0f, 0.0f}, {1.0f, 0.0f}, {0.0f, 1.0f}, {1.0f, 1.0f}};
	for (int i = 0; i < 4; ++i) {
		v[i].pos[0] = px[i];
		v[i].pos[1] = py[i];
		v[i].uv[0] = uv[i][0];
		v[i].uv[1] = uv[i][1];
		v[i].color[0] = v[i].color[1] = v[i].color[2] = 1.0f;
		v[i].color[3] = alpha;
	}
}

static void update_warped_quad(int quad, float x0, float y0, float x1, float y1,
			       int panorama, int crop_office) {
	if (quad < 0 || quad >= SCENE_QUAD_COUNT)
		return;
	vertex_t *v = vertex_buffer[g_frame_index] + quad * SCENE_VERTEX_STRIDE;
	PerspectiveVertex mesh[PERSPECTIVE_VERTICES];
	unsigned count = perspective_mesh(mesh, x0, y0, x1 - x0, y1 - y0, 480.0f, panorama);
	for (unsigned i = 0; i < count; ++i) {
		v[i].pos[0] = mesh[i].x;
		v[i].pos[1] = mesh[i].y;
		v[i].uv[0] = mesh[i].u;
		v[i].uv[1] = mesh[i].v;
		float u = v[i].uv[0];
		if (crop_office)
			v[i].uv[0] = office_u0 + u * (office_u1 - office_u0);
		v[i].pos[0] = viewport_sx * (v[i].pos[0] * (2.0f / 960.0f) - 1.0f);
		v[i].pos[1] = viewport_sy * (1.0f - v[i].pos[1] * (2.0f / 540.0f));
		v[i].color[0] = v[i].color[1] = v[i].color[2] = 1.0f;
		v[i].color[3] = 1.0f;
	}
	quad_vertex_count[quad] = (u16)count;
}

static void init_geometry(void) {
	/* One geometry copy per display buffer lets CPU pan updates avoid
	 * overwriting vertices the RSX may still be reading. Fit a 16:9 game
	 * viewport into the active display mode without distorting it. */
	float screen_aspect = (float)display_width / display_height;
	viewport_fit_sx = screen_aspect > (16.0f / 9.0f) ? (16.0f / 9.0f) / screen_aspect : 1.0f;
	viewport_fit_sy = screen_aspect < (16.0f / 9.0f) ? screen_aspect / (16.0f / 9.0f) : 1.0f;
	viewport_sx = viewport_fit_sx;
	viewport_sy = viewport_fit_sy;
	memset(quad_vertex_count, 0, sizeof(quad_vertex_count));
	vertex_t *all = (vertex_t *)local_align(128, COLOR_BUFFER_NUM * SCENE_QUAD_COUNT * SCENE_VERTEX_STRIDE * sizeof(vertex_t));
	for (u32 i = 0; i < COLOR_BUFFER_NUM; ++i) {
		vertex_buffer[i] = all + i * SCENE_QUAD_COUNT * SCENE_VERTEX_STRIDE;
		write_quad(vertex_buffer[i], 0, 0, 960, 540, 1.0f);
		quad_vertex_count[0] = 4;
		cellGcmAddressToOffset(vertex_buffer[i], &vertex_buffer_offset[i]);
	}
}

/* Android display modes: fit the 16:9 view, fill the active output, or
 * present the source in the centered 4:3 safe area. The extra mode changes
 * are applied to every quad, including HUD and menus. */
static void apply_display_mode(int mode) {
	if (mode == applied_display_mode)
		return;
	viewport_sx = viewport_fit_sx;
	viewport_sy = viewport_fit_sy;
	if (mode == 1) {
		viewport_sx = 1.0f;
		viewport_sy = 1.0f;
	} else if (mode == 2) {
		float aspect = (float)display_width / display_height;
		if (aspect > (4.0f / 3.0f))
			viewport_sx = (4.0f / 3.0f) / aspect;
		else
			viewport_sy = aspect / (4.0f / 3.0f);
	}
	applied_display_mode = mode;
}

static void update_view_pan(int pan) {
	/* The office image is 1200x540 and the game's logical viewport is
	 * 960x540. Map the simulation's 0..320 pan to the available 240 px. */
	office_u0 = 0.0f;
	office_u1 = 1.0f;
	if (texture_width > 960) {
		float max_offset = (float)(texture_width - 960);
		float offset = max_offset * (float)pan / 320.0f;
		office_u0 = offset / texture_width;
		office_u1 = (offset + 960.0f) / texture_width;
	}
	update_warped_quad(0, 0, 0, 960, 540, office_panorama, 1);
}

static void update_screen_quad(int quad) {
	vertex_t *v = vertex_buffer[g_frame_index] + quad * SCENE_VERTEX_STRIDE;
	write_quad(v, 0, 0, 960, 540, 1.0f);
	quad_vertex_count[quad] = 4;
}

static void update_sprite_quad_profile(int quad, int handle, int x, int y, int pan,
				      int panorama) {
	const ImageDef *im = scene_image(handle);
	if (!im || quad < 0 || quad >= SCENE_QUAD_COUNT)
		return;
	float x0 = (x - pan - im->hotspot_x) * 0.75f;
	float y0 = 2.0f + (y - im->hotspot_y) * 0.75f;
	float x1 = x0 + im->width * 0.75f;
	float y1 = y0 + im->height * 0.75f;
	update_warped_quad(quad, x0, y0, x1, y1, panorama, 0);
}

static void update_sprite_quad(int quad, int handle, int x, int y, int pan) {
	update_sprite_quad_profile(quad, handle, x, y, pan, office_panorama);
}

static void update_flat_sprite_quad(int quad, int handle, int x, int y, int pan) {
	update_sprite_quad_profile(quad, handle, x, y, pan, PANORAMA_OFF);
}

static const SceneTexture *scene_texture(int handle) {
	if (handle == CAPTION_TEXTURE_HANDLE && caption_texture.offset)
		return &caption_texture;
	for (int i = 0; i < scene_texture_count; ++i)
		if (scene_textures[i].handle == handle && scene_textures[i].offset)
			return &scene_textures[i];
	return NULL;
}

static void draw_scene_sprite(CellGcmContextData *ctx, int quad, int handle);

static int init_caption_bank(void) {
	const unsigned count = sizeof(packed_subtitles) / sizeof(*packed_subtitles);
	char subtitles_path[128];
	snprintf(subtitles_path, sizeof(subtitles_path), "%s/ui/subtitles.pack", data_root);
	FILE *f = fopen(subtitles_path, "rb");
	if (!f) {
		RELEASE_LOG("  subtitle bank missing; captions need fnaf1/ui/subtitles.pack\n");
		return -1;
	}
	if (fseek(f, 0, SEEK_END)) {
		fclose(f);
		return -1;
	}
	long size = ftell(f);
	if (size <= 0 || size > 16 * 1024 * 1024 || fseek(f, 0, SEEK_SET)) {
		fclose(f);
		return -1;
	}
	caption_pack = (unsigned char *)malloc((size_t)size);
	if (!caption_pack || fread(caption_pack, 1, (size_t)size, f) != (size_t)size) {
		free(caption_pack);
		caption_pack = NULL;
		fclose(f);
		return -1;
	}
	fclose(f);
	caption_pack_size = (size_t)size;
	unsigned max_width = 0, max_height = 0;
	for (unsigned i = 0; i < count; ++i) {
		if (packed_subtitles[i].width > max_width) max_width = packed_subtitles[i].width;
		if (packed_subtitles[i].height > max_height) max_height = packed_subtitles[i].height;
	}
	if (!max_width || !max_height || max_width > 1024 || max_height > 256) return -1;
	caption_mask_capacity = max_width * max_height;
	caption_mask = (unsigned char *)malloc(caption_mask_capacity);
	if (!caption_mask) return -1;
	u32 pitch = (max_width * 4 + 63) & ~63u;
	caption_pixels = (u32 *)local_align(128, pitch * max_height);
	if (cellGcmAddressToOffset(caption_pixels, &caption_texture.offset)) return -1;
	caption_texture.handle = CAPTION_TEXTURE_HANDLE;
	caption_texture.pitch = pitch;
	RELEASE_LOG("  subtitle bank loaded: %u cues, max %ux%u\n", count, max_width, max_height);
	return 0;
}

static int caption_texture_set(CellGcmContextData *ctx, int handle) {
	const unsigned count = sizeof(packed_subtitles) / sizeof(*packed_subtitles);
	if (handle < 1024 || (unsigned)(handle - 1024) >= count || !caption_pack || !caption_mask)
		return -1;
	if (caption_cached_handle == handle)
		return 0;
	const PackedSubtitle *entry = &packed_subtitles[handle - 1024];
	unsigned pixels = (unsigned)entry->width * entry->height;
	if (!entry->width || !entry->height || pixels > caption_mask_capacity ||
	    entry->offset > caption_pack_size || entry->size > caption_pack_size - entry->offset)
		return -1;
	uLongf decoded = pixels;
	if (uncompress(caption_mask, &decoded, caption_pack + entry->offset, entry->size) != Z_OK ||
	    decoded != pixels)
		return -1;
	/* The texture is reused for each cue. Wait only when its contents change,
	 * so the RSX cannot sample a buffer while the PPU is rewriting it. */
	cellGcmFinish(ctx, 1);
	for (unsigned y = 0; y < entry->height; ++y) {
		u32 *dst = (u32 *)((unsigned char *)caption_pixels + y * caption_texture.pitch);
		for (unsigned x = 0; x < entry->width; ++x) {
			unsigned mask = caption_mask[y * entry->width + x];
			unsigned alpha = 223 + (32 * mask + 127) / 255;
			unsigned value = (mask * 255 + alpha / 2) / alpha;
			dst[x] = (alpha << 24) | (value << 16) | (value << 8) | value;
		}
	}
	caption_texture.width = entry->width;
	caption_texture.height = entry->height;
	caption_cached_handle = handle;
	return 0;
}

static void draw_caption(CellGcmContextData *ctx, int quad, int handle, int y) {
	if (caption_texture_set(ctx, handle))
		return;
	float x = (960.0f - caption_texture.width) * 0.5f;
	write_quad(vertex_buffer[g_frame_index] + quad * SCENE_VERTEX_STRIDE,
	           x, (float)y, x + caption_texture.width, (float)y + caption_texture.height, 1.0f);
	quad_vertex_count[quad] = 4;
	draw_scene_sprite(ctx, quad, CAPTION_TEXTURE_HANDLE);
}

static const ForcedCue *find_forced_cue(int language, const char *key, unsigned step) {
	for (unsigned i = 0; i < sizeof(forced_cues) / sizeof(*forced_cues); ++i) {
		const ForcedCue *cue = &forced_cues[i];
		if (cue->enabled && cue->language == language && cue->step == (int)step &&
		    strcmp(cue->key, key) == 0)
			return cue;
	}
	return NULL;
}

static void draw_forced_cue(CellGcmContextData *ctx, const Game *game,
			    const char *key, unsigned step, int y, int quad) {
	if (!game->save.options.forced)
		return;
	const ForcedCue *cue = find_forced_cue(game->save.options.language, key, step);
	if (cue)
		draw_caption(ctx, quad, cue->handle, y);
}

static void draw_game_captions(CellGcmContextData *ctx, const Game *game) {
	if (!caption_pack || !caption_mask)
		return;
	int forced_quad = CAPTION_QUAD_FORCED;
	if (game->phase == G_NEWSPAPER) {
		draw_forced_cue(ctx, game, "13-ad", (game->phase_ms / 1000u) % 8u, 452, forced_quad);
		return;
	}
	if (game->phase == G_ENDING) {
		const char *key = game->night == 5 ? "12-the end" :
				  game->night == 6 ? "14-the end 2" : "16-the end 3";
		unsigned steps = game->night == 7 ? 4u : 3u;
		draw_forced_cue(ctx, game, key, (game->phase_ms / 3000u) % steps, 20, forced_quad);
		return;
	}
	if (game->phase != G_PLAY && game->phase != G_PAUSE)
		return;
	if (game->monitor && !game->monitor_ms) {
		int feeds[3], feed_count = game_camera_feeds(game, feeds);
		int animation = feed_count > 0 ? feeds[0] : -1;
		if (game->fox == 0 && game->camera == 2)
			draw_forced_cue(ctx, game, "piratecove", 0, 407, forced_quad);
		if (animation == 23)
			draw_forced_cue(ctx, game, "23", (game->elapsed / 3000u) % 5u, 407, forced_quad);
		if (animation >= 69 && animation <= 72) {
			static const unsigned steps[] = {9, 8, 7, 8};
			char key[3] = {'7', (char)('0' + animation - 70), 0};
			if (animation == 69) { key[0] = '6'; key[1] = '9'; }
			draw_forced_cue(ctx, game, key,
				(game->elapsed / 3000u) % steps[animation - 69], 407, forced_quad);
		}
		if (animation == 68)
			draw_forced_cue(ctx, game, "68", 0, 407, forced_quad);
		if (animation == 73)
			draw_forced_cue(ctx, game, "73", 0, 407, forced_quad);
	}
	if (!game->save.options.subtitles || !game_phone_can_mute(game) || game->night > 4)
		return;
	for (unsigned i = 0; i < sizeof(subtitle_cues) / sizeof(*subtitle_cues); ++i) {
		const SubtitleCue *cue = &subtitle_cues[i];
		if (cue->language == game->save.options.language && cue->track == game->night &&
		    game->elapsed >= (unsigned)cue->time && game->elapsed < (unsigned)cue->end) {
			draw_caption(ctx, CAPTION_QUAD_VOICE, cue->handle, 20);
			break;
		}
	}
}

static void draw_scene_sprite(CellGcmContextData *ctx, int quad, int handle) {
	const SceneTexture *texture = scene_texture(handle);
	if (!texture)
		return;
	bind_scene_texture(ctx, texture);
	cellGcmSetBlendEnable(ctx, CELL_GCM_TRUE);
	cellGcmSetBlendEquation(ctx, CELL_GCM_FUNC_ADD, CELL_GCM_FUNC_ADD);
	cellGcmSetBlendFunc(ctx, CELL_GCM_SRC_ALPHA, CELL_GCM_ONE_MINUS_SRC_ALPHA,
	                    CELL_GCM_ONE, CELL_GCM_ONE_MINUS_SRC_ALPHA);
	rsxDrawVertexArray(ctx, GCM_TYPE_TRIANGLE_STRIP,
			   quad * SCENE_VERTEX_STRIDE, quad_vertex_count[quad]);
}

static void draw_office_plushies(CellGcmContextData *ctx, const Game *game,
					 int pan, int dark) {
	static const int objects[4] = {139, 140, 141, 163};
	static const int x[4] = {650, 585, 905, 773};
	static const int y[4] = {355, 485, 485, 483};
	int animation = dark ? 12 : 0;
	for (int i = 0; i < 4; ++i) {
		if (!game->save.options.plush[i])
			continue;
		int handle = scene_art(objects[i], animation, 0);
		if (!scene_texture(handle))
			continue;
		int quad = 7 + i;
		update_sprite_quad(quad, handle, x[i], y[i], pan);
		draw_scene_sprite(ctx, quad, handle);
	}
}

static void draw_office_fan(CellGcmContextData *ctx, const Game *game, int pan) {
	int count = scene_art_count(59, 0);
	if (count <= 0) return;
	/* Main Room object 59's Android animation speed is 99. */
	int frame = (int)((game->elapsed * 99u * 60u / 100000u) % (unsigned)count);
	int handle = scene_art(59, 0, frame);
	update_sprite_quad(11, handle, 0, 0, pan);
	draw_scene_sprite(ctx, 11, handle);
}

static void draw_room_controls(CellGcmContextData *ctx, const Game *game, int pan,
				       int show_panels) {
	int door_handles[2];
	int panel_handles[2];
	int light_handles[2] = {-1, -1};
	for (int side = 0; side < 2; ++side) {
		int door_animation = game->door_ms[side]
		                         ? (game->door[side] ? 12 : 14)
		                         : (game->door[side] ? 13 : 0);
		int door_frame = game->door_ms[side]
		                     ? (((game->door_ms[side] - 1) * DOOR_FPS) / 1000)
		                     : 0;
		int button_animation = game->door[side]
		                          ? (game->light[side] ? 14 : 12)
		                          : (game->light[side] ? 13 : 0);
		door_handles[side] = scene_art(60 + side, door_animation, door_frame);
		panel_handles[side] = scene_art(side ? 66 : 62, button_animation, 0);
		if (game_light_visible(game, side)) {
			int anim = side ? (game->position[2] == 100 ? 15 : 13)
			                : (game->position[1] == 99 ? 14 : 12);
			light_handles[side] = scene_art(134, anim, 0);
		}
	}
	for (int side = 0; side < 2; ++side) {
		int quad = 5 + side;
		if (light_handles[side] >= 0) {
			update_sprite_quad(quad, light_handles[side], 0, 0, pan);
			draw_scene_sprite(ctx, quad, light_handles[side]);
		}
	}
	update_sprite_quad(1, door_handles[0], 72, -1, pan);
	update_sprite_quad(2, door_handles[1], 1270, -1, pan);
	draw_scene_sprite(ctx, 1, door_handles[0]);
	draw_scene_sprite(ctx, 2, door_handles[1]);
	if (show_panels) {
		update_sprite_quad(3, panel_handles[0], 48, 390, pan);
		update_sprite_quad(4, panel_handles[1], 1546, 400, pan);
		draw_scene_sprite(ctx, 3, panel_handles[0]);
		draw_scene_sprite(ctx, 4, panel_handles[1]);
	}
}

static void draw_room_control_panels(CellGcmContextData *ctx, const Game *game,
					     int pan) {
	for (int side = 0; side < 2; ++side) {
		int button_animation = game->door[side]
			                          ? (game->light[side] ? 14 : 12)
			                          : (game->light[side] ? 13 : 0);
		int panel_handle = scene_art(side ? 66 : 62, button_animation, 0);
		update_sprite_quad(3 + side, panel_handle,
		                   side ? 1546 : 48, side ? 400 : 390, pan);
		draw_scene_sprite(ctx, 3 + side, panel_handle);
	}
}

static unsigned title_hash(unsigned x) {
	x ^= x >> 16;
	x *= 0x7feb352du;
	x ^= x >> 15;
	x *= 0x846ca68bu;
	return x ^ (x >> 16);
}

static void draw_title_background(CellGcmContextData *ctx, unsigned ms) {
	unsigned roll = title_hash(ms / 80u + 17u);
	int face_anim = roll % 100u == 99 ? 14 : roll % 100u == 98 ? 13 : roll % 100u == 97 ? 12 : 0;
	int face = scene_art(10, face_anim, 0);
	update_flat_sprite_quad(0, face, 0, 0, 0);
	draw_scene_sprite(ctx, 0, face);
	int noise = scene_art(9, 0, (ms / 21u) % (unsigned)(scene_art_count(9, 0) ? scene_art_count(9, 0) : 1));
	const ImageDef *noise_im = scene_image(noise);
	const SceneTexture *noise_tex = scene_texture(noise);
	if (noise_im && noise_tex) {
		unsigned alpha = 155u - title_hash(ms / 80u + 71u) % 100u;
		write_quad(vertex_buffer[g_frame_index] + SCENE_VERTEX_STRIDE,
		           0, 2 - noise_im->hotspot_y * 0.75f,
		           960, 2 + (noise_im->height - noise_im->hotspot_y) * 0.75f,
		           (float)alpha / 255.0f);
		quad_vertex_count[1] = 4;
		draw_scene_sprite(ctx, 1, noise_tex->handle);
	}
	unsigned glitch = title_hash(ms / 300u + 73u);
	if (glitch % 3u != 1u) {
		int band = scene_art(17, 0, (ms / 200u) %
		                     (unsigned)(scene_art_count(17, 0) ? scene_art_count(17, 0) : 1));
		const ImageDef *im = scene_image(band);
		if (im && scene_texture(band)) {
			write_quad(vertex_buffer[g_frame_index] + 2 * SCENE_VERTEX_STRIDE,
			           0, 2 - im->hotspot_y * 0.75f, 960,
			           2 + (im->height - im->hotspot_y) * 0.75f, 0.19f);
			quad_vertex_count[2] = 4;
			draw_scene_sprite(ctx, 2, band);
		}
	}
	int band = scene_art(18, 0, 0);
	if (scene_texture(band)) {
		write_quad(vertex_buffer[g_frame_index] + 3 * SCENE_VERTEX_STRIDE,
		           0, (float)((ms / 5u) % 620u) - 38, 960,
		           (float)((ms / 5u) % 620u) - 14, 0.09f);
		quad_vertex_count[3] = 4;
		draw_scene_sprite(ctx, 3, band);
	}
}

static void draw_title_menu(CellGcmContextData *ctx, const Game *game) {
	/* Scene 3 object anchors from generated_android_ui.h in the Vita reference. */
	static const struct { int object, x, y; } widgets[] = {
		{12,277,406}, {13,278,486}, {20,289,566}, {24,329,646},
		{34,1127,566}, {33,1128,646}, {36,199,486}, {37,196,566},
		{11,173,32}, {21,201,302}, {22,278,302}, {32,353,302}
	};
	static const int ids[] = {12,13,20,24,34,33};
	draw_title_background(ctx, game->phase_ms);
	if (game->phase == G_CONFIRM_NEW) {
		int left = game->selection ? 37 : 36;
		int right = game->selection ? 36 : 37;
		for (unsigned i = 0; i < sizeof(widgets)/sizeof(widgets[0]); ++i) {
			if (widgets[i].object == left || widgets[i].object == right) {
				int handle = scene_art(widgets[i].object, 0, 0), quad = 6 + (widgets[i].object == right);
				update_flat_sprite_quad(quad, handle, widgets[i].x, widgets[i].y, 0);
				draw_scene_sprite(ctx, quad, handle);
			}
		}
		cellDbgFontPrintf(0.18f, 0.53f, 0.95f, 0xffffffffu, "Start a new game?");
		cellDbgFontPrintf(0.18f, 0.59f, 0.85f, 0xffffd080u, "UP: Yes     DOWN: Cancel");
	} else {
		int count = 4 + (game->save.unlocked >= 6) + (game->save.unlocked >= 7);
		for (int i = 0; i < count; ++i) {
			int object = game_title_action(game, i);
			object = ids[object];
			for (unsigned w = 0; w < sizeof(widgets)/sizeof(widgets[0]); ++w)
				if (widgets[w].object == object) {
					int handle = scene_art(object, 0, 0), quad = 6 + i;
					update_flat_sprite_quad(quad, handle, widgets[w].x, widgets[w].y, 0);
					draw_scene_sprite(ctx, quad, handle);
				}
		}
		int selection_obj = ids[game_title_action(game, game->selection)];
		for (unsigned w = 0; w < sizeof(widgets)/sizeof(widgets[0]); ++w)
			if (widgets[w].object == selection_obj) {
				int cursor = scene_art(14, 0, 0);
				const ImageDef *button = scene_image(scene_art(selection_obj, 0, 0));
				int left = widgets[w].x - (button ? button->hotspot_x : 0);
				update_flat_sprite_quad(13, cursor, left - 36, widgets[w].y, 0);
				draw_scene_sprite(ctx, 13, cursor);
			}
	}
	int logo = scene_art(11, 0, 0);
	update_flat_sprite_quad(14, logo, 173, 32, 0);
	draw_scene_sprite(ctx, 14, logo);
	const SceneTexture *credit = scene_texture(7058);
	if (credit) {
		float x = 704.0f * 0.75f;
		float y = 2.0f + 664.0f * 0.75f;
		write_quad(vertex_buffer[g_frame_index] + 21 * SCENE_VERTEX_STRIDE,
		           x, y, x + credit->width * 0.5f, y + credit->height * 0.5f, 1.0f);
		quad_vertex_count[21] = 4;
		draw_scene_sprite(ctx, 21, 7058);
	}
	for (int i = 0; i < 3; ++i)
		if (game->save.stars & (1 << i)) {
			int objects[] = {21,22,32}, handle = scene_art(objects[i], 0, 0);
			for (unsigned w = 0; w < sizeof(widgets)/sizeof(widgets[0]); ++w)
				if (widgets[w].object == objects[i]) {
					update_flat_sprite_quad(22 + i, handle, widgets[w].x, widgets[w].y, 0);
					draw_scene_sprite(ctx, 22 + i, handle);
				}
		}
	/* Draw the saved progress label last so the cursor, stars, and title
	 * overlays cannot cover it during their animated frames. */
	int night_handle = 7050 + (game->save.next_night > 0 ? game->save.next_night - 1 : 0);
	const SceneTexture *night_texture = scene_texture(night_handle);
	if (night_texture) {
		const float night_y = 2.0f + 496.0f * 0.75f;
		write_quad(vertex_buffer[g_frame_index] + 19 * SCENE_VERTEX_STRIDE,
		           176.0f * 0.75f, night_y,
		           176.0f * 0.75f + night_texture->width * 0.5f,
		           night_y + night_texture->height * 0.5f, 1.0f);
		quad_vertex_count[19] = 4;
		draw_scene_sprite(ctx, 19, night_handle);
	}
}

static void draw_menu_art(CellGcmContextData *ctx, int quad, int object, int animation,
			  int frame, int x, int y) {
	int handle = scene_art(object, animation, frame);
	if (handle < 0 || !scene_texture(handle)) return;
	update_flat_sprite_quad(quad, handle, x, y, 0);
	draw_scene_sprite(ctx, quad, handle);
}

static void draw_menu_text(CellGcmContextData *ctx, int quad, int handle, int x, int y) {
	const SceneTexture *texture = scene_texture(handle);
	if (!texture) return;
	/* Title strings are baked at 2x for clean downsampling; their logical
	 * dimensions and Android scene anchors remain unchanged. */
	float scale = handle >= 7050 && handle <= 7058 ? 0.5f : 1.0f;
	write_quad(vertex_buffer[g_frame_index] + quad * SCENE_VERTEX_STRIDE,
	           x * 0.75f, 2.0f + y * 0.75f,
	           x * 0.75f + texture->width * scale,
	           2.0f + y * 0.75f + texture->height * scale, 1.0f);
	quad_vertex_count[quad] = 4;
	draw_scene_sprite(ctx, quad, handle);
}

static void draw_menu_cursor(CellGcmContextData *ctx, int quad, int x, int y) {
	/* The original cursor helper applies the -36 px anchor offset, then the
	 * sprite transform applies the image hotspot once. */
	draw_menu_art(ctx, quad, 14, 0, 0, x - 36, y);
}

static void draw_fullscreen_texture(CellGcmContextData *ctx, int quad, int handle, float alpha) {
	if (!scene_texture(handle) || alpha <= 0.0f) return;
	write_quad(vertex_buffer[g_frame_index] + quad * SCENE_VERTEX_STRIDE,
	           0, 2, 960, 542, alpha);
	quad_vertex_count[quad] = 4;
	draw_scene_sprite(ctx, quad, handle);
}

static int screen_fade_alpha(unsigned ms, unsigned duration, unsigned fade_in, unsigned fade_out) {
	if (fade_in && ms < fade_in)
		return 255 - (int)(ms * 255u / fade_in);
	if (fade_out && ms > duration - fade_out)
		return (int)((ms - (duration - fade_out)) * 255u / fade_out);
	return 0;
}

static void draw_warning_screen(CellGcmContextData *ctx, const Game *game) {
	int warning = scene_art(0, 0, 0);
	if (scene_texture(warning)) {
		/* The source warning artwork is a centered transparent text sprite on
		 * black. Coordinates are in the APK's 1280x720 scene space. */
		update_sprite_quad_profile(0, warning, 640, 360, 0, PANORAMA_OFF);
		draw_scene_sprite(ctx, 0, warning);
	}
	int fade = screen_fade_alpha(game->phase_ms, WARNING_DURATION_MS,
	                             WARNING_FADE_MS, WARNING_FADE_MS);
	if (fade > 0)
		draw_fullscreen_texture(ctx, 1, 194, (float)fade / 255.0f);
}

static void draw_newspaper_screen(CellGcmContextData *ctx, const Game *game) {
	/* The Android ad/newspaper is a full-screen 960x540 prepared image. */
	draw_fullscreen_texture(ctx, 0, 574, 1.0f);
	unsigned fade_out_start = NEWSPAPER_DURATION_MS - NEWSPAPER_FADE_MS - CINEMATIC_NUDGE_MS;
	int alpha = 0;
	if (game->phase_ms < NEWSPAPER_FADE_MS)
		alpha = 255 - (int)(game->phase_ms * 255u / NEWSPAPER_FADE_MS);
	else if (game->phase_ms > fade_out_start)
		alpha = (int)((game->phase_ms - fade_out_start) * 255u / NEWSPAPER_FADE_MS);
	if (alpha > 255) alpha = 255;
	if (alpha > 0)
		draw_fullscreen_texture(ctx, 1, 194, (float)alpha / 255.0f);
}

static void draw_night_loading_card(CellGcmContextData *ctx, const Game *game) {
	int animation = game->night == 1 ? 0 : game->night + 10;
	draw_menu_art(ctx, 0, 45, 0, 0, 646, 285);
	draw_menu_art(ctx, 1, 46, animation, 0, 646, 351);
	int alpha = screen_fade_alpha(game->phase_ms, NIGHT_CARD_DURATION_MS,
	                              WARNING_FADE_MS, NIGHT_CARD_FADE_OUT_MS);
	if (alpha > 0)
		draw_fullscreen_texture(ctx, 2, 194, (float)alpha / 255.0f);
	int frame = (int)(game->phase_ms * 45u / 1000u);
	if (frame < scene_art_count(44, 0)) {
		int handle = scene_art(44, 0, frame);
		const ImageDef *image = scene_image(handle);
		if (image && scene_texture(handle)) {
			write_quad(vertex_buffer[g_frame_index] + 3 * SCENE_VERTEX_STRIDE,
			           0, 2 - image->hotspot_y * 0.75f, 960,
			           2 + (image->height - image->hotspot_y) * 0.75f, 1.0f);
			quad_vertex_count[3] = 4;
			draw_scene_sprite(ctx, 3, handle);
		}
	}
}

static void draw_source_sprite(CellGcmContextData *ctx, int quad, int handle, float x, float y) {
	const ImageDef *image = scene_image(handle);
	if (!image || !scene_texture(handle)) return;
	float x0 = (x - image->hotspot_x) * 0.75f;
	float y0 = 2.0f + (y - image->hotspot_y) * 0.75f;
	write_quad(vertex_buffer[g_frame_index] + quad * SCENE_VERTEX_STRIDE,
	           x0, y0, x0 + image->width * 0.75f, y0 + image->height * 0.75f, 1.0f);
	quad_vertex_count[quad] = 4;
	draw_scene_sprite(ctx, quad, handle);
}

static void draw_rare_event_image(CellGcmContextData *ctx, int handle,
					  float x, float y, int pan, int quad) {
	u32 source_width, source_height;
	if (!load_rare_event_cpu_image(handle, &source_width, &source_height))
		return;
	const ImageDef *image = scene_image(handle);
	if (!image || !texture_pixels || !office_background_backup ||
	    source_width > texture_width || source_height > texture_height)
		return;
	cellGcmFinish(ctx, 1);
	memset(texture_pixels, 0, (size_t)texture_pitch * texture_height);
	for (u32 row = 0; row < source_height; ++row) {
		u32 *dst = (u32 *)((unsigned char *)texture_pixels + (size_t)row * texture_pitch);
		const unsigned char *src = rare_event_rgba + (size_t)row * source_width * 4;
		for (u32 col = 0; col < source_width; ++col)
			dst[col] = ((u32)src[col * 4 + 3] << 24) |
			           ((u32)src[col * 4] << 16) |
			           ((u32)src[col * 4 + 1] << 8) | src[col * 4 + 2];
	}
	cellGcmFlush(ctx);
	float x0 = (x - pan - image->hotspot_x) * 0.75f;
	float y0 = 2.0f + (y - image->hotspot_y) * 0.75f;
	float x1 = x0 + image->width * 0.75f;
	float y1 = y0 + image->height * 0.75f;
	write_quad(vertex_buffer[g_frame_index] + quad * SCENE_VERTEX_STRIDE,
	           x0, y0, x1, y1, 1.0f);
	for (int i = 0; i < 4; ++i) {
		vertex_buffer[g_frame_index][quad * SCENE_VERTEX_STRIDE + i].uv[0] *=
			(float)source_width / texture_width;
		vertex_buffer[g_frame_index][quad * SCENE_VERTEX_STRIDE + i].uv[1] *=
			(float)source_height / texture_height;
	}
	quad_vertex_count[quad] = 4;
	bind_texture(ctx);
	cellGcmSetBlendEnable(ctx, CELL_GCM_TRUE);
	cellGcmSetBlendEquation(ctx, CELL_GCM_FUNC_ADD, CELL_GCM_FUNC_ADD);
	cellGcmSetBlendFunc(ctx, CELL_GCM_SRC_ALPHA, CELL_GCM_ONE_MINUS_SRC_ALPHA,
	                    CELL_GCM_ONE, CELL_GCM_ONE_MINUS_SRC_ALPHA);
	rsxDrawVertexArray(ctx, GCM_TYPE_TRIANGLE_STRIP,
	                   quad * SCENE_VERTEX_STRIDE, quad_vertex_count[quad]);
	cellGcmFinish(ctx, 1);
	memcpy(texture_pixels, office_background_backup,
	       (size_t)texture_pitch * texture_height);
}

typedef struct {
	int frame_offset;
	int image;
	float x, y;
} HallucinationFlash;

/* Frame-by-frame timings measured from the supplied original-game GIF. It is
 * 30 fps: after the first flash, visible images occur at captured frames
 * 0, 2, 9, 10, and 14; each occupies one captured frame. */
static const HallucinationFlash hallucination_flashes[HALLUCINATION_FLASH_COUNT] = {
	{0, 5, -257.0f, -246.0f},  /* IT'S ME, upper-left */
	{2, 5, 0.0f, 0.0f},        /* IT'S ME, lower-right */
	{9, 525, 0.0f, 0.0f},      /* Freddy */
	{10, 7, 0.0f, 0.0f},       /* Bonnie */
	{14, 5, -257.0f, -246.0f} /* IT'S ME, upper-left */
};

static int hallucination_flash_image(const Game *game, float *x, float *y) {
	if (game->phase != G_PLAY || !game->hallucination_left || game->monitor ||
	    game->monitor_ms)
		return -1;
	unsigned elapsed = HALLUCINATION_DURATION_MS - game->hallucination_left;
	for (int i = 0; i < HALLUCINATION_FLASH_COUNT; ++i) {
		unsigned begin = (unsigned)hallucination_flashes[i].frame_offset * 1000 /
		                 HALLUCINATION_REFERENCE_FPS;
		unsigned end = (unsigned)(hallucination_flashes[i].frame_offset + 1) * 1000 /
		               HALLUCINATION_REFERENCE_FPS;
		if (elapsed >= begin && elapsed < end) {
			*x = hallucination_flashes[i].x;
			*y = hallucination_flashes[i].y;
			return hallucination_flashes[i].image;
		}
	}
	return -1;
}

static void apply_rare_event_visuals(CellGcmContextData *ctx, const Game *game,
					     int pan, int hallucination_image,
					     float hallucination_x, float hallucination_y) {
	if (game->phase != G_PLAY)
		return;
	if (game->golden == 2 && !game->monitor)
		draw_rare_event_image(ctx, scene_art(124, 0, 0), 660, 478, pan, 44);
	if (hallucination_image >= 0) {
		/* Flash only for the source frame, then let the ordinary office render
		 * underneath again until the next scheduled image. */
		draw_fullscreen_texture(ctx, 46, 194, 1.0f);
		draw_rare_event_image(ctx, hallucination_image, hallucination_x,
		                      hallucination_y, 0, 45);
	}
}

static void draw_win_screen(CellGcmContextData *ctx, const Game *game) {
	float roll = game->phase_ms <= WIN_ROLL_START_MS ? 0.0f
	           : game->phase_ms >= WIN_CHEER_MS ? 1.0f
	           : (game->phase_ms - WIN_ROLL_START_MS) / (float)WIN_ROLL_MS;
	int fading = game->phase_ms < WIN_ROLL_START_MS;
	draw_source_sprite(ctx, 6, 350, 544.0f + 8.0f * roll, 298.0f - 112.0f * roll);
	if (fading) {
		float alpha = (float)game->phase_ms / WIN_ROLL_START_MS;
		if (alpha > 1.0f) alpha = 1.0f;
		draw_fullscreen_texture(ctx, 7, 194, alpha);
	} else {
		draw_source_sprite(ctx, 8, 351, 548.0f + 8.0f * roll, 408.0f - 112.0f * roll);
		/* Android masks the moving digits with two black strips, leaving the
		 * center slot visible while 5 rolls away and 6 rolls into place. */
		const float bars[2][4] = {{0, 2, 960, 225.5f}, {0, 279.5f, 960, 262.5f}};
		for (int i = 0; i < 2; ++i) {
			write_quad(vertex_buffer[g_frame_index] + (9 + i) * SCENE_VERTEX_STRIDE,
			           bars[i][0], bars[i][1], bars[i][2], bars[i][1] + bars[i][3], 1.0f);
			quad_vertex_count[9 + i] = 4;
			draw_scene_sprite(ctx, 9 + i, 194);
		}
	}
	draw_source_sprite(ctx, 11, 352, 640, 296);
	if (game->phase_ms > WIN_DURATION_MS - ENDING_FADE_MS) {
		float alpha = (float)(game->phase_ms - (WIN_DURATION_MS - ENDING_FADE_MS)) /
		              ENDING_FADE_MS;
		if (alpha > 1.0f) alpha = 1.0f;
		draw_fullscreen_texture(ctx, 12, 194, alpha);
	}
}

static void draw_ending_screen(CellGcmContextData *ctx, const Game *game) {
	/* Android/APK asset mapping: Night 5 is the white $120 "see you next
	 * week" card; Night 6 is the pink $120.50 overtime card. */
	int background;
	switch (game->night) {
	case 5: background = 58; break;
	case 6: background = 39; break;
	default: background = 126; break;
	}
	if (texture_pixels) {
		/* Reuse the existing office texture allocation. A new large RSX texture
		 * at ending time can exhaust the console's remaining local heap. */
		if (!ending_background_shown) {
			char path[96];
			snprintf(path, sizeof(path), "%s/sprites/%04d.rgba", data_root, background);
			RELEASE_LOG("  ending night=%d asset=%04d\n", game->night, background);
			FILE *f = fopen(path, "rb");
			unsigned char header[12];
			unsigned char *rgba = NULL;
			if (f && fread(header, 1, sizeof(header), f) == sizeof(header) &&
			    fspi_header_valid(header)) {
				ending_background_width = (u32)header[4] | ((u32)header[5] << 8);
				ending_background_height = (u32)header[6] | ((u32)header[7] << 8);
				size_t bytes = (size_t)ending_background_width * ending_background_height * 4;
				if (ending_background_width > texture_width ||
				    ending_background_height > texture_height || !bytes)
					ending_background_width = ending_background_height = 0;
				else
					rgba = (unsigned char *)malloc(bytes);
				if (rgba && read_fspi_pixels(f, header, bytes, rgba)) {
				cellGcmFinish(ctx, 1);
				for (u32 y = 0; y < ending_background_height; ++y) {
					u32 *dst = (u32 *)((unsigned char *)texture_pixels + (size_t)y * texture_pitch);
					for (u32 x = 0; x < ending_background_width; ++x) {
						const unsigned char *src = rgba + ((size_t)y * ending_background_width + x) * 4;
						dst[x] = ((u32)src[3] << 24) | ((u32)src[0] << 16) |
						         ((u32)src[1] << 8) | src[2];
					}
				}
				ending_background_shown = 1;
			} else {
				RELEASE_LOG("  ending image %04d read failed\n", background);
			}
			free(rgba);
			if (f) fclose(f);
		}
		}
		if (ending_background_shown) {
			SceneTexture texture = {background, ending_background_width, ending_background_height,
			                        texture_pitch, texture_offset};
			write_quad(vertex_buffer[g_frame_index], 0, 2, 960, 542, 1.0f);
			quad_vertex_count[0] = 4;
			bind_scene_texture(ctx, &texture);
			cellGcmSetBlendEnable(ctx, CELL_GCM_FALSE);
			rsxDrawVertexArray(ctx, GCM_TYPE_TRIANGLE_STRIP, 0, quad_vertex_count[0]);
		}
	}
	unsigned fade_start = ENDING_HOLD_MS - CINEMATIC_NUDGE_MS * (unsigned)game->cinematic_tapped;
	if (game->phase_ms > fade_start) {
		float alpha = (float)(game->phase_ms - fade_start) / ENDING_FADE_MS;
		if (alpha > 1.0f) alpha = 1.0f;
		draw_fullscreen_texture(ctx, 1, 194, alpha);
	}
}

static const FoxyBounds *foxy_frame_bounds(int source) {
	for (unsigned i = 0; i < sizeof(foxy_bounds) / sizeof(foxy_bounds[0]); ++i)
		if (foxy_bounds[i].source == source) return &foxy_bounds[i];
	return NULL;
}

/* Decode into the destination itself, then expand rows backwards into the
 * aligned pitch. This avoids a second full-size allocation while loading. */
static int decode_foxy_frame(ScareCpuFrame *frame, int source, unsigned char *pixels) {
	const FoxyBounds *bounds = foxy_frame_bounds(source);
	if (!bounds || !pixels || bounds->width > FOXY_TEXTURE_WIDTH ||
	    bounds->height > FOXY_TEXTURE_HEIGHT) return 0;
	char path[128];
	snprintf(path, sizeof(path), "%s/sprites/%05d.rgba", data_root,
	         FOXY_COMPOSITE_HANDLE_BASE + source);
	FILE *f = fopen(path, "rb");
	if (!f) return 0;
	unsigned char header[12];
	int ok = fread(header, 1, sizeof(header), f) == sizeof(header) && fspi_header_valid(header);
	u32 width = ok ? (u32)header[4] | ((u32)header[5] << 8) : 0;
	u32 height = ok ? (u32)header[6] | ((u32)header[7] << 8) : 0;
	if (width != bounds->width || height != bounds->height) ok = 0;
	if (ok) ok = read_fspi_pixels(f, header, (size_t)width * height * 4, pixels);
	fclose(f);
	if (!ok) return 0;
	for (int y = (int)height - 1; y >= 0; --y) {
		u32 *dst = (u32 *)(pixels + (size_t)y * bounds->pitch);
		for (int x = (int)width - 1; x >= 0; --x) {
			const unsigned char *src = pixels + ((size_t)y * width + x) * 4;
			u32 argb = ((u32)src[3] << 24) | ((u32)src[0] << 16) |
			           ((u32)src[1] << 8) | src[2];
			dst[x] = argb;
		}
	}
	frame->handle = source;
	frame->width = width;
	frame->height = height;
	frame->pitch = bounds->pitch;
	frame->pixels = pixels;
	return 1;
}

static void foxy_cache_worker(uint64_t arg) {
	(void)arg;
	const ScareAnimation *animation = scare_animation(3);
	uint64_t started_us = sys_time_get_system_time();
	size_t offset = 0;
	if (animation && animation->count > 0 && animation->count <= SCARE_MAX_FRAMES) {
		for (int i = 0; i < animation->count; ++i) {
			const FoxyBounds *bounds = foxy_frame_bounds(animation->frames[i]);
			size_t bytes = bounds ? (size_t)bounds->pitch * bounds->height : 0;
			if (!bytes || offset + bytes > FOXY_CACHE_BYTES ||
			    !decode_foxy_frame(&foxy_cpu_frames[i], animation->frames[i], foxy_cache_pool + offset))
				break;
			offset += bytes;
			__sync_synchronize();
			foxy_cache_loaded = i + 1;
		}
	}
	__sync_synchronize();
	foxy_cache_status = animation && foxy_cache_loaded == animation->count ? 2 : -1;
	RELEASE_LOG("  Foxy cropped cache %s frames=%d/%d bytes=%u load_ms=%u\n",
	       foxy_cache_status == 2 ? "ready" : "incomplete", foxy_cache_loaded,
	       animation ? animation->count : 0, (unsigned)offset,
	       (unsigned)((sys_time_get_system_time() - started_us) / 1000));
	sys_ppu_thread_exit(0);
}

static uint64_t scare_retry_us[6];
static int load_scare_sequence(int killer) {
	const ScareAnimation *animation = scare_animation(killer);
	if (!animation || animation->count <= 0 || animation->count > SCARE_MAX_FRAMES)
		return 0;
	/* The cropped sequence occupies one reserved PPU allocation. Loading
	 * runs in the background and publishes each frame as it becomes ready. */
	if (killer == 3) {
		if (foxy_cache_status == 0 && foxy_cache_pool) {
			foxy_cache_status = 1;
			int rc = sys_ppu_thread_create(&foxy_cache_thread, foxy_cache_worker, 0,
			                               1200, 0x10000,
			                               SYS_PPU_THREAD_CREATE_JOINABLE, "foxy_cache");
			if (rc) {
				foxy_cache_status = -1;
				RELEASE_LOG("  Foxy scare preload thread failed: %d\n", rc);
			}
		}
		return 1; /* The bounded single-frame buffer is available as a fallback. */
	}
	int dedicated = killer == 1 && bonnie_bank;
	if (dedicated && __atomic_load_n(&bonnie_ready, __ATOMIC_ACQUIRE)) return 1;
	if (!dedicated && scare_cpu_killer == killer && scare_cpu_frame_count == animation->count)
		return 1;
	/* Reuse local GPU memory first. Longer sequences can spill into PPU RAM. */
	{
		size_t bank_used = 0;
		size_t tail_used = 0;
		uint64_t load_started_us = sys_time_get_system_time();
		size_t loaded_bytes = 0;
		const char *failure = "unknown";
		ScareCpuFrame *frames = dedicated ? bonnie_frames : scare_cpu_frames;
		unsigned char *bank = dedicated ? bonnie_bank : scare_bank;
		size_t capacity = dedicated ? BONNIE_BYTES : SCARE_BANK_BYTES;
		int loaded = 0;
		if (!dedicated) {
			for (int i = 0; i < scare_cpu_frame_count; ++i)
				free(scare_cpu_frames[i].pixels);
			scare_cpu_frame_count = 0;
			scare_cpu_killer = -1;
		}
		memset(frames, 0, sizeof(scare_cpu_frames));
		for (int i = 0; i < animation->count; ++i) {
			int source = animation->frames[i];
			char path[96];
			/* The outage frames are stored under their original handles. */
			int file_handle = killer == SCARE_POWER_OUT ? source : canonical_sprite_handle(9000 + source);
			snprintf(path, sizeof(path), "%s/sprites/%04d.rgba", data_root, file_handle);
			FILE *f = fopen(path, "rb");
			if (!f) {
				failure = "open";
				break;
			}
			unsigned char header[12];
			if (fread(header, 1, sizeof(header), f) != sizeof(header) || !fspi_header_valid(header)) {
				failure = "header";
				fclose(f);
				break;
			}
			u32 width = (u32)header[4] | ((u32)header[5] << 8);
			u32 height = (u32)header[6] | ((u32)header[7] << 8);
			if (!width || !height || width > SCARE_MAX_WIDTH || height > SCARE_MAX_HEIGHT) {
				failure = "dimensions";
				fclose(f);
				break;
			}
			size_t source_size = (size_t)width * height * 4;
			u32 pitch = (width * 4 + 63) & ~63u;
			unsigned char *pixels = (unsigned char *)malloc((size_t)pitch * height);
			/* Most scare frames have no row padding. Decode directly into their
			 * destination to avoid another full-frame allocation. */
			unsigned char *rgba = pitch == width * 4 ? pixels : (unsigned char *)malloc(source_size);
			if (!rgba || !pixels || !read_fspi_pixels(f, header, source_size, rgba)) {
				failure = !rgba || !pixels ? "allocation" : "decode";
				if (rgba != pixels) free(rgba);
				free(pixels);
				fclose(f);
				break;
			}
			fclose(f);
			if (pitch != width * 4) memset(pixels, 0, (size_t)pitch * height);
			for (u32 y = 0; y < height; ++y) {
				u32 *dst = (u32 *)(pixels + (size_t)y * pitch);
				for (u32 x = 0; x < width; ++x) {
					const unsigned char *src = rgba + ((size_t)y * width + x) * 4;
					dst[x] = ((u32)src[3] << 24) | ((u32)src[0] << 16) |
					         ((u32)src[1] << 8) | src[2];
				}
			}
			if (rgba != pixels) free(rgba);
			ScareCpuFrame *frame = &frames[loaded++];
			size_t bytes = (size_t)pitch * height;
			if (bank && bytes <= capacity - bank_used) {
				memcpy(bank + bank_used, pixels, bytes);
				free(pixels);
				pixels = NULL;
				frame->rsx_offset = (dedicated ? bonnie_offset : scare_bank_offset) + (u32)bank_used;
				frame->mapped_main = dedicated;
				bank_used += (bytes + 127u) & ~(size_t)127u;
			} else if ((killer == 0 || killer == SCARE_POWER_OUT) && freddy_tail &&
			           bytes <= FREDDY_TAIL_BYTES - tail_used) {
				memcpy(freddy_tail + tail_used, pixels, bytes);
				free(pixels);
				pixels = NULL;
				frame->mapped_main = 1;
				frame->rsx_offset = freddy_offset + (u32)tail_used;
				tail_used += (bytes + 127u) & ~(size_t)127u;
			}
			frame->handle = source;
			frame->width = width;
			frame->height = height;
			frame->pitch = pitch;
			frame->pixels = pixels;
			loaded_bytes += source_size;
		}
		if (loaded == animation->count) {
			__sync_synchronize();
			if (dedicated) {
				__atomic_store_n(&bonnie_ready, 1, __ATOMIC_RELEASE);
			} else {
				scare_cpu_frame_count = loaded;
				scare_cpu_killer = killer;
			}
			uint64_t elapsed_us = sys_time_get_system_time() - load_started_us;
			RELEASE_LOG("  scare cache ready killer=%d frames=%d bytes=%u load_ms=%u tail=%u\n",
			       killer, loaded, (unsigned)loaded_bytes,
			       (unsigned)(elapsed_us / 1000), (unsigned)tail_used);
		} else {
			RELEASE_LOG("  scare cache incomplete killer=%d frames=%d/%d image=%04d reason=%s\n",
			       killer, loaded, animation->count,
			       (killer == SCARE_POWER_OUT ? 0 : 9000) + animation->frames[loaded], failure);
			scare_retry_us[killer] = sys_time_get_system_time() + 3000000;
			for (int i = 0; i < loaded; ++i)
				free(frames[i].pixels);
			memset(frames, 0, sizeof(scare_cpu_frames));
			return 0;
		}
	}
	return 1;
}

/* Freddy occupies mapped main memory. Bonnie and Chica share disjoint
 * ranges in local memory. The power-out sequence can borrow both after play. */
static size_t indexed_offset(int killer, int frame) {
	return (size_t)(frame + (killer == 2 ? 11 : 0)) * INDEX_FRAME_BYTES;
}

static int build_indexed_cache(void) {
	uint64_t start = sys_time_get_system_time();
	unsigned char *rgba = malloc(INDEX_PIXELS * 4);
	IndexedFrame *packed = calloc(1, sizeof(*packed));
	uint16_t *slots = malloc(65536 * sizeof(*slots));
	int ok = 0, loaded = 0, peak = 0;
	if (!rgba || !packed || !slots) goto done;
	for (int killer = 0; killer < 3; ++killer) {
		const ScareAnimation *a = scare_animation(killer);
		if (a->count != (killer == 0 ? 31 : killer == 1 ? 11 : 16)) goto done;
		for (int i = 0; i < a->count; ++i) {
			char path[128];
			snprintf(path, sizeof(path), "%s/sprites/%04d.rgba", data_root,
			         canonical_sprite_handle(9000 + a->frames[i]));
			FILE *f = fopen(path, "rb");
			if (!f) goto done;
			unsigned char header[12];
			int valid = fread(header, 1, 12, f) == 12 && fspi_header_valid(header) &&
			            (header[4] | (header[5] << 8)) == 960 &&
			            (header[6] | (header[7] << 8)) == 432 &&
			            read_fspi_pixels(f, header, INDEX_PIXELS * 4, rgba);
			fclose(f);
			if (!valid) goto done;
			int colors = pack_scare(packed, slots, rgba);
			if (!colors) goto done;
			if (colors > peak) peak = colors;
			memcpy((killer ? scare_bank : indexed_host) + indexed_offset(killer, i),
			       packed, sizeof(*packed));
			++loaded;
		}
	}
	ok = 1;
done:
	free(slots);
	free(packed);
	free(rgba);
	RELEASE_LOG("  indexed scares frames=%d/58 max_colors=%d load_ms=%llu\n",
	       loaded, peak, (unsigned long long)((sys_time_get_system_time() - start) / 1000));
	return ok;
}

static void preload_scare_worker(uint64_t killer) {
	if (killer == LOAD_INDEXED) indexed_result = build_indexed_cache();
	else load_scare_sequence((int)killer);
	__atomic_store_n(&scare_loader_done, 1, __ATOMIC_RELEASE);
	sys_ppu_thread_exit(0);
}

static void finish_scare_load(void) {
	if (loading_killer < 0) return;
	uint64_t result;
	sys_ppu_thread_join(scare_loader, &result);
	if (loading_killer == LOAD_INDEXED) {
		indexed_ready = indexed_result;
		if (!indexed_ready) indexed_enabled = 0;
	}
	loading_killer = -1;
}

static void start_indexed_cache(CellGcmContextData *ctx) {
	if (!indexed_enabled || indexed_ready || loading_killer >= 0) return;
	if (scare_bank_in_use) cellGcmFinish(ctx, 1);
	scare_bank_in_use = 0;
	for (int i = 0; i < scare_cpu_frame_count; ++i) free(scare_cpu_frames[i].pixels);
	scare_cpu_frame_count = 0;
	scare_cpu_killer = -1;
	__atomic_store_n(&bonnie_ready, 0, __ATOMIC_RELEASE);
	__atomic_store_n(&scare_loader_done, 0, __ATOMIC_RELAXED);
	if (!sys_ppu_thread_create(&scare_loader, preload_scare_worker, LOAD_INDEXED,
	                           1200, 0x20000, SYS_PPU_THREAD_CREATE_JOINABLE, "scare_pack"))
		loading_killer = LOAD_INDEXED;
	else indexed_enabled = 0;
}

static int request_scare(CellGcmContextData *ctx, int killer, int required) {
	if (killer == 3) return load_scare_sequence(3);
	if (!scare_animation(killer)) return 0;
	if (loading_killer == LOAD_INDEXED) {
		if (!__atomic_load_n(&scare_loader_done, __ATOMIC_ACQUIRE)) return 0;
		finish_scare_load();
	}
	if (indexed_ready && killer >= 0 && killer <= 2) return 1;
	if (killer == SCARE_POWER_OUT) indexed_ready = 0;
	if (killer == 1 && __atomic_load_n(&bonnie_ready, __ATOMIC_ACQUIRE)) return 1;
	if (loading_killer == 1 && bonnie_bank && scare_cpu_killer == killer) return 1;
	if (loading_killer >= 0) {
		if (!required && !__atomic_load_n(&scare_loader_done, __ATOMIC_ACQUIRE)) return 0;
		finish_scare_load();
	}
	if (scare_cpu_killer == killer) return 1;
	if (sys_time_get_system_time() < scare_retry_us[killer] && !required) return 0;
	if (scare_bank_in_use) {
		cellGcmFinish(ctx, 1);
		scare_bank_in_use = 0;
	}
	/* Invalidate the overlapping owner before publishing a worker request. */
	if (freddy_tail && (killer == 0 || killer == SCARE_POWER_OUT))
		__atomic_store_n(&bonnie_ready, 0, __ATOMIC_RELEASE);
	if (freddy_tail && killer == 1 && scare_cpu_killer == 0)
		scare_cpu_killer = -1;
	if (required) {
		static uint64_t failed_until[6];
		if (sys_time_get_system_time() < failed_until[killer]) return 0;
		if (load_scare_sequence(killer)) return 1;
		failed_until[killer] = scare_retry_us[killer];
		return 0;
	}
	__atomic_store_n(&scare_loader_done, 0, __ATOMIC_RELAXED);
	if (!sys_ppu_thread_create(&scare_loader, preload_scare_worker, (uint64_t)killer,
	                           1200, 0x20000, SYS_PPU_THREAD_CREATE_JOINABLE, "scare_load"))
		loading_killer = killer;
	return 0;
}

static int load_foxy_cpu_frame(int source) {
	if (foxy_cpu_frame.handle == source) return 1;
	if (!foxy_cpu_frame.pixels)
		foxy_cpu_frame.pixels = (unsigned char *)memalign(128, (size_t)FOXY_TEXTURE_PITCH * FOXY_TEXTURE_HEIGHT);
	if (!foxy_cpu_frame.pixels) return 0;
	foxy_cpu_frame.handle = -1;
	return decode_foxy_frame(&foxy_cpu_frame, source, foxy_cpu_frame.pixels);
}

static void draw_scare_fallback(CellGcmContextData *ctx) {
	/* Keep a visible room frame if the sequence cannot be loaded. */
	write_quad(vertex_buffer[g_frame_index], 0, 0, 960, 540, 1.0f);
	vertex_t *v = vertex_buffer[g_frame_index];
	v[0].uv[0] = v[2].uv[0] = office_u0;
	v[1].uv[0] = v[3].uv[0] = office_u1;
	bind_texture(ctx);
	cellGcmSetBlendEnable(ctx, CELL_GCM_FALSE);
	rsxDrawVertexArray(ctx, GCM_TYPE_TRIANGLE_STRIP, 0, 4);
}

static void draw_scare_screen(CellGcmContextData *ctx, const Game *game, unsigned elapsed_ms) {
	const ScareAnimation *animation = scare_animation(game->killer);
	/* During a tablet descent the office can still be displayed while
	 * loading finishes. Never join the decoder on the lowering animation. */
	if (!animation || animation->count <= 0 ||
	    !request_scare(ctx, game->killer, game->phase == G_SCARE && game->killer != 0 &&
	                                      game->killer != SCARE_POWER_OUT)) {
		if (game->killer != 3 && game->killer != SCARE_POWER_OUT) draw_scare_fallback(ctx);
		return;
	}
	int frame_index = scare_frame(game->killer, elapsed_ms);
	int source_handle = animation->frames[frame_index];
	ScareCpuFrame *cpu;
	int indexed = indexed_ready && game->killer >= 0 && game->killer <= 2;
	ScareCpuFrame resident = {0};
	if (indexed) {
		resident.width = 960;
		resident.height = 432;
		resident.pitch = 960 * 4;
		resident.mapped_main = game->killer == 0;
		resident.rsx_offset = (resident.mapped_main ? indexed_host_offset : scare_bank_offset)
		                    + (u32)indexed_offset(game->killer, frame_index);
		cpu = &resident;
	} else if (game->killer == 3) {
		if (frame_index < foxy_cache_loaded) {
			__sync_synchronize();
			if (frame_index >= animation->count || !foxy_cpu_frames[frame_index].pixels)
				return; /* The office has already been submitted. */
			cpu = &foxy_cpu_frames[frame_index];
		} else {
			if (foxy_cpu_frame.handle != source_handle) foxy_perf.fallback_loads++;
			if (!load_foxy_cpu_frame(source_handle)) return;
			cpu = &foxy_cpu_frame;
		}
	} else if (game->killer == 1 && bonnie_bank) {
		cpu = &bonnie_frames[frame_index];
	} else {
		if (frame_index >= scare_cpu_frame_count) return;
		cpu = &scare_cpu_frames[frame_index];
	}
	if (!texture_pixels || cpu->width > texture_width || cpu->height > texture_height ||
	    cpu->pitch < cpu->width * sizeof(u32))
		return;
	const ImageDef *image = scene_image(source_handle);
	if (!image) return;
	if (game->killer == 3) {
		if (!scare_texture_pixels[0] || !cpu->width || !cpu->height ||
		    cpu->width > FOXY_TEXTURE_WIDTH || cpu->height > FOXY_TEXTURE_HEIGHT) {
			return;
		}
		int slot = -1;
		for (int i = 0; i < FOXY_TEXTURE_COUNT; ++i)
			if (scare_texture_handle[i] == source_handle) slot = i;
		if (slot < 0) {
			slot = (scare_texture_slot + 1) % FOXY_TEXTURE_COUNT;
			/* Only wait for this slot's last draw. Other slots can remain
			 * in flight without draining the entire RSX command queue. */
			volatile u32 *label = (volatile u32 *)cellGcmGetLabelAddress(FOXY_LABEL_BASE + slot);
			if (scare_texture_fence[slot]) {
				uint64_t wait_start = sys_time_get_system_time();
				cellGcmFlush(ctx);
				while (*label != scare_texture_fence[slot]) usleep(100);
				foxy_perf.slot_wait_us += sys_time_get_system_time() - wait_start;
			}
			for (u32 y = 0; y < cpu->height; ++y)
				memcpy((unsigned char *)scare_texture_pixels[slot] + (size_t)y * FOXY_TEXTURE_PITCH,
				       cpu->pixels + (size_t)y * cpu->pitch, cpu->width * sizeof(u32));
			__sync_synchronize();
			cellGcmSetInvalidateTextureCache(ctx, CELL_GCM_INVALIDATE_TEXTURE);
			scare_texture_handle[slot] = source_handle;
			foxy_perf.uploads++;
		}
		scare_texture_slot = slot;
		/* USB logging flushes on every printf. Collect playback timings in
		 * memory and write one summary after the scare instead of per frame. */
		uint64_t now = sys_time_get_system_time();
		if (!foxy_perf.active) {
			foxy_perf.active = 1;
			foxy_perf.last_frame = frame_index;
		} else {
			uint64_t interval = now - foxy_perf.last_draw_us;
			if (interval > foxy_perf.max_interval_us) foxy_perf.max_interval_us = interval;
			if (frame_index > foxy_perf.last_frame + 1)
				foxy_perf.skipped += frame_index - foxy_perf.last_frame - 1;
			foxy_perf.last_frame = frame_index;
		}
		foxy_perf.last_draw_us = now;
		foxy_perf.draws++;
		SceneTexture foxy_texture = {source_handle, cpu->width,
	                            cpu->height, FOXY_TEXTURE_PITCH,
		                            scare_texture_offset[slot]};
		/* Map the cropped foreground back onto the same panorama as the room. */
		const FoxyBounds *bounds = foxy_frame_bounds(source_handle);
		if (!bounds || office_u1 <= office_u0) return;
		float scale = 960.0f / (office_u1 - office_u0);
		float x0 = ((float)bounds->x / 1200.0f - office_u0) * scale;
		float x1 = ((float)(bounds->x + bounds->width) / 1200.0f - office_u0) * scale;
		/* RSX may still read the office vertices in slot 0. Keep the crop
		 * separate from the room, controls (1-6), plushies (7-10) and fan (11). */
		enum { FOXY_QUAD = 12 };
		update_warped_quad(FOXY_QUAD, x0, (float)bounds->y, x1,
		                   (float)(bounds->y + bounds->height), office_panorama, 0);
		if (!quad_vertex_count[FOXY_QUAD]) return;
		bind_scene_texture(ctx, &foxy_texture);
		cellGcmSetBlendEnable(ctx, CELL_GCM_TRUE);
		cellGcmSetBlendEquation(ctx, CELL_GCM_FUNC_ADD, CELL_GCM_FUNC_ADD);
		cellGcmSetBlendFunc(ctx, CELL_GCM_SRC_ALPHA, CELL_GCM_ONE_MINUS_SRC_ALPHA,
		                    CELL_GCM_ONE, CELL_GCM_ONE_MINUS_SRC_ALPHA);
		rsxDrawVertexArray(ctx, GCM_TYPE_TRIANGLE_STRIP,
		                   FOXY_QUAD * SCENE_VERTEX_STRIDE, quad_vertex_count[FOXY_QUAD]);
		if (++scare_fence_serial == 0) ++scare_fence_serial;
		scare_texture_fence[slot] = scare_fence_serial;
		cellGcmSetWriteBackEndLabel(ctx, FOXY_LABEL_BASE + slot, scare_fence_serial);
		return;
	}
	SceneTexture texture = {source_handle, cpu->width, cpu->height,
	                        cpu->pitch, cpu->rsx_offset};
	int mapped = cpu->mapped_main;
	if (!cpu->pixels) {
		if (!scare_bank_in_use) {
			__sync_synchronize();
			cellGcmSetInvalidateTextureCache(ctx, CELL_GCM_INVALIDATE_TEXTURE);
			scare_bank_in_use = 1;
		}
	} else {
		cellGcmFinish(ctx, 1);
		for (u32 y = 0; y < cpu->height; ++y)
			memcpy((unsigned char *)texture_pixels + (size_t)y * texture_pitch,
			       cpu->pixels + (size_t)y * cpu->pitch, (size_t)cpu->width * sizeof(u32));
		cellGcmSetInvalidateTextureCache(ctx, CELL_GCM_INVALIDATE_TEXTURE);
		texture.pitch = texture_pitch;
		texture.offset = texture_offset;
	}
	int scare_quad = game->killer == SCARE_POWER_OUT ? 12 : 0;
	if (game->killer == SCARE_POWER_OUT) {
		/* Android animates object 164 from the bottom of the office into a
		 * full-screen Freddy image; retain its source anchor and image hotspot. */
		float x0 = (40.0f - image->hotspot_x) * 0.75f;
		float y0 = 2.0f + (28.0f - image->hotspot_y) * 0.75f;
		write_quad(vertex_buffer[g_frame_index] + scare_quad * SCENE_VERTEX_STRIDE,
		           x0, y0, x0 + image->width * 0.75f,
		           y0 + image->height * 0.75f, 1.0f);
	} else {
		/* The Android scare artwork is 20:9. Preserve its aspect ratio and
		 * show the full source inside the 16:9 game area instead of zoom-cropping
		 * the sides. */
		float width = image->width * 0.75f;
		float height = image->height * 0.75f;
		float scale = 960.0f / width;
		if (height * scale > 540.0f)
			scale = 540.0f / height;
		width *= scale;
		height *= scale;
		float x0 = (960.0f - width) * 0.5f;
		float y0 = 2.0f + (540.0f - height) * 0.5f;
		write_quad(vertex_buffer[g_frame_index] + 0 * SCENE_VERTEX_STRIDE,
		           x0, y0, x0 + width, y0 + height, 1.0f);
	}
	quad_vertex_count[scare_quad] = 4;
	if (indexed) {
		u8 location = mapped ? CELL_GCM_LOCATION_MAIN : CELL_GCM_LOCATION_LOCAL;
		cellGcmSetFragmentProgram(ctx, indexed_program, indexed_fp_offset);
		bind_plane(ctx, 480, 432, 1920, texture.offset, location, 0, CELL_GCM_TEXTURE_NEAREST);
		bind_plane(ctx, 256, 152, 1024, texture.offset + INDEX_BYTES, location, 1, CELL_GCM_TEXTURE_NEAREST);
	} else if (mapped)
		bind_texture_desc_at(ctx, texture.width, texture.height, texture.pitch,
		                     texture.offset, CELL_GCM_LOCATION_MAIN);
	else
		bind_scene_texture(ctx, &texture);
	cellGcmSetBlendEnable(ctx, CELL_GCM_FALSE);
	rsxDrawVertexArray(ctx, GCM_TYPE_TRIANGLE_STRIP, scare_quad * SCENE_VERTEX_STRIDE, 4);
	if (indexed) {
		cellGcmSetTextureControl(ctx, 1, CELL_GCM_FALSE, 0, 0, CELL_GCM_TEXTURE_MAX_ANISO_1);
		cellGcmSetFragmentProgram(ctx, fpo, fp_offset);
	}
}

static void draw_dead_screen(CellGcmContextData *ctx, const Game *game) {
	/* Android scene 07 holds its static for 10 seconds, then fades that static
	 * away over scene 11's game-over card. The original Vita renderer reaches
	 * the same screen at DEAD_STATIC_MS. */
	if (game->phase_ms >= DEAD_STATIC_MS) {
		if (!gameover_background_state) {
			gameover_background_state = -1;
			char path_buffer[128];
			snprintf(path_buffer, sizeof(path_buffer), "%s/sprites/0358.rgba", data_root);
			const char *path = path_buffer;
			FILE *f = fopen(path, "rb");
			if (f) {
				unsigned char header[12];
				if (fread(header, 1, sizeof(header), f) == sizeof(header) &&
				    fspi_header_valid(header)) {
					u32 width = (u32)header[4] | ((u32)header[5] << 8);
					u32 height = (u32)header[6] | ((u32)header[7] << 8);
					if (width == 960 && height == 540 && texture_pixels &&
					    texture_width >= width && texture_height >= height) {
						size_t bytes = (size_t)width * height * 4;
						unsigned char *rgba = (unsigned char *)malloc(bytes);
						if (rgba && read_fspi_pixels(f, header, bytes, rgba)) {
							cellGcmFinish(ctx, 1);
							for (u32 y = 0; y < height; ++y) {
								u32 *dst = (u32 *)((unsigned char *)texture_pixels +
								                  (size_t)y * texture_pitch);
								for (u32 x = 0; x < width; ++x) {
									const unsigned char *src = rgba + ((size_t)y * width + x) * 4;
									dst[x] = ((u32)src[3] << 24) | ((u32)src[0] << 16) |
									         ((u32)src[1] << 8) | src[2];
								}
							}
							gameover_background_state = 1;
							gameover_background_shown = 1;
						} else {
							RELEASE_LOG("  game-over background read failed\n");
						}
						free(rgba);
					}
				}
				fclose(f);
			}
		}
		if (gameover_background_state == 1) {
			SceneTexture background = {358, 960, 540, texture_pitch, texture_offset};
			write_quad(vertex_buffer[g_frame_index], 0, 2, 960, 542, 1.0f);
			quad_vertex_count[0] = 4;
			bind_scene_texture(ctx, &background);
			cellGcmSetBlendEnable(ctx, CELL_GCM_FALSE);
			rsxDrawVertexArray(ctx, GCM_TYPE_TRIANGLE_STRIP, 0, quad_vertex_count[0]);
			/* Android scene 11 instance 4: Backdrop 2 (image 471). */
			write_quad(vertex_buffer[g_frame_index] + SCENE_VERTEX_STRIDE,
			           784.5f, 497.0f, 939.0f, 517.0f, 1.0f);
			quad_vertex_count[1] = 4;
			draw_scene_sprite(ctx, 1, 471);
		}
	}
	if (game->phase_ms > DEAD_DURATION_MS - DEAD_FADE_MS) {
		float alpha = (float)(game->phase_ms - (DEAD_DURATION_MS - DEAD_FADE_MS)) /
		              DEAD_FADE_MS;
		if (alpha > 1.0f) alpha = 1.0f;
		draw_fullscreen_texture(ctx, 2, 194, alpha);
		return;
	}
	if (game->phase_ms >= DEAD_STATIC_MS + DEAD_REVEAL_MS)
		return;
	float alpha = game->phase_ms <= DEAD_STATIC_MS ? 1.0f :
	              (float)(DEAD_STATIC_MS + DEAD_REVEAL_MS - game->phase_ms) /
	              DEAD_REVEAL_MS;
	int frame = (int)(game->phase_ms / 22u) % scene_art_count(9, 0);
	int handle = scene_art(9, 0, frame);
	const ImageDef *image = scene_image(handle);
	if (!image || !scene_texture(handle)) return;
	float width = image->width * 0.75f;
	float height = image->height * 0.75f;
	float x0 = (960.0f - width) * 0.5f;
	float y0 = 2.0f + (540.0f - height) * 0.5f;
	write_quad(vertex_buffer[g_frame_index], x0, y0, x0 + width,
	           y0 + height, alpha);
	quad_vertex_count[0] = 4;
	draw_scene_sprite(ctx, 0, handle);
}

static int load_outage_background(int handle) {
	int index = handle == 396 ? 1 : 0;
	OutageBackground *background = &outage_backgrounds[index];
	if (background->pixels) return 0;
	char path[96];
	snprintf(path, sizeof(path), "%s/sprites/%04d.rgba", data_root,
	         canonical_sprite_handle(handle));
	FILE *f = fopen(path, "rb");
	if (!f) return -1;
	unsigned char header[12];
	if (fread(header, 1, sizeof(header), f) != sizeof(header) || !fspi_header_valid(header)) {
		fclose(f);
		return -1;
	}
	u32 width = (u32)header[4] | ((u32)header[5] << 8);
	u32 height = (u32)header[6] | ((u32)header[7] << 8);
	if (width != texture_width || height != texture_height) {
		fclose(f);
		RELEASE_LOG("  outage image %04d has unexpected size %ux%u\n", handle, width, height);
		return -1;
	}
	size_t bytes = (size_t)width * height * 4;
	unsigned char *rgba = (unsigned char *)malloc(bytes);
	u32 *pixels = (u32 *)malloc((size_t)texture_pitch * height);
	if (!rgba || !pixels || !read_fspi_pixels(f, header, bytes, rgba)) {
		free(rgba);
		free(pixels);
		fclose(f);
		return -1;
	}
	fclose(f);
	memset(pixels, 0, (size_t)texture_pitch * height);
	for (u32 y = 0; y < height; ++y) {
		u32 *dst = (u32 *)((unsigned char *)pixels + (size_t)y * texture_pitch);
		for (u32 x = 0; x < width; ++x) {
			const unsigned char *src = rgba + ((size_t)y * width + x) * 4;
			dst[x] = ((u32)src[3] << 24) | ((u32)src[0] << 16) |
			         ((u32)src[1] << 8) | src[2];
		}
	}
	free(rgba);
	background->width = width;
	background->height = height;
	background->pitch = texture_pitch;
	background->pixels = pixels;
	return 0;
}

static void draw_outage_screen(CellGcmContextData *ctx, const Game *game, int pan) {
	(void)pan;
	/* Scene 5 animation 46/image 395 is the blue-lit office. Animation 47/image
	 * 396 adds Freddy at the left doorway; event groups 419-422 and 427/431
	 * switch between these during the music. Swap into the already allocated
	 * office texture to avoid increasing RSX memory during the outage. */
	static const unsigned char flicker_pattern[20] = {
		1, 0, 1, 0, 0, 1, 0, 0, 0, 1,
		0, 0, 1, 0, 0, 0, 0, 1, 0, 0
	};
	unsigned tick = (game->phase_ms / 100u) % 20u;
	int show_freddy = game->outage_stage == 1 && flicker_pattern[tick];
	int handle = show_freddy ? 396 : 395;
	if (load_outage_background(395) || load_outage_background(396)) return;
	if (outage_background_shown != handle) {
		OutageBackground *background = &outage_backgrounds[show_freddy ? 1 : 0];
		memcpy(texture_pixels, background->pixels,
		       (size_t)texture_pitch * texture_height);
		outage_background_shown = handle;
	}
	if (game->outage_stage >= 2) {
		/* The reference clip holds the blue office through the music, then
		 * cuts rapidly toward black before Freddy's low, initially hidden frames. */
		const float final_alpha = 0.03f;
		float alpha = game->phase == G_SCARE || game->phase_ms >= 100u
		                  ? final_alpha
		                  : 1.0f - (1.0f - final_alpha) *
		                               (float)game->phase_ms / 100.0f;
		vertex_t *vertices = vertex_buffer[g_frame_index];
		for (u16 i = 0; i < quad_vertex_count[0]; ++i)
			vertices[i].color[3] = alpha;
		cellGcmSetBlendEnable(ctx, CELL_GCM_TRUE);
		cellGcmSetBlendEquation(ctx, CELL_GCM_FUNC_ADD, CELL_GCM_FUNC_ADD);
		cellGcmSetBlendFunc(ctx, CELL_GCM_SRC_ALPHA,
		                    CELL_GCM_ONE_MINUS_SRC_ALPHA,
		                    CELL_GCM_ONE, CELL_GCM_ONE_MINUS_SRC_ALPHA);
	} else {
		cellGcmSetBlendEnable(ctx, CELL_GCM_FALSE);
	}
	rsxDrawVertexArray(ctx, GCM_TYPE_TRIANGLE_STRIP, 0, quad_vertex_count[0]);
}

static void draw_back_cursor(CellGcmContextData *ctx, int quad) {
	/* Align the arrow to the Back sprite's left edge, using the original
	 * sprite hotspot rather than treating its anchor as its visible edge. */
	const ImageDef *back = scene_image(scene_art(202, 0, 0));
	int x = 1167 - (back ? back->hotspot_x : 0);
	draw_menu_cursor(ctx, quad, x, 646);
}

static void draw_options_menu(CellGcmContextData *ctx, const Game *g) {
	static const int label_ids[] = {7009,7011,7013,7012,7014,7010};
	static const int label_x[] = {176,176,176,688,688,688};
	static const int label_y[] = {80,240,400,240,400,80};
	static const int art_objects[] = {211,212,213,221,222,223};
	static const int art_x[] = {384,384,384,896,896,896};
	static const int art_y[] = {166,326,486,326,486,166};
	const GameOptions *o = &g->save.options;
	draw_title_background(ctx, g->phase_ms);
	for (int i=0;i<6;++i) {
		draw_menu_text(ctx,21+i,label_ids[i],label_x[i],label_y[i]);
		if(i==0 && o->display==2) {
			draw_menu_text(ctx,27,7032,304,136);
			continue;
		}
		int value = i==0 ? (o->display==1 ? 0 : 1)
			: i==1 ? !o->perspective : i==2 ? !o->vibration
			: i==3 ? o->subtitles : i==4 ? o->forced : o->language;
		draw_menu_art(ctx,27+i,art_objects[i],0,value,art_x[i],art_y[i]);
	}
	draw_menu_art(ctx,34,202,0,0,1167,646);
	static const int cx[]={176,176,176,688,688,688};
	static const int cy[]={166,326,486,326,486,166};
	if (g->selection < 6) draw_menu_cursor(ctx,35,cx[g->selection],cy[g->selection]);
	else draw_back_cursor(ctx,35);
}

static void draw_audio_menu(CellGcmContextData *ctx, const Game *g) {
	draw_title_background(ctx,g->phase_ms);
	draw_menu_text(ctx,21,7029,176,80); draw_menu_text(ctx,22,7030,688,80);
	draw_menu_art(ctx,23,221,0,g->save.options.music,384,166);
	draw_menu_text(ctx,24,7036+g->save.options.volume/10,800,136);
	draw_menu_art(ctx,25,202,0,0,1167,646);
	draw_menu_cursor(ctx,26,g->selection==0?176:g->selection==1?688:1167,
	                 g->selection==2?646:166);
}

static void draw_extras_menu(CellGcmContextData *ctx, const Game *g) {
	const GameOptions *o=&g->save.options;
	int tab=g->selection<3?0:g->selection<7?g->selection-2:0;
	draw_title_background(ctx,g->phase_ms);
	int shade=scene_art(194,0,0);
	/* Android scene 20 darkens only the product information panel. */
	if(scene_texture(shade)){
		write_quad(vertex_buffer[g_frame_index]+20*SCENE_VERTEX_STRIDE,18,81,702,207,0.60f);
		quad_vertex_count[20]=4;draw_scene_sprite(ctx,20,shade);
	}
	static const int icons[]={232,233,234,235,247};
	for(int i=0;i<5;++i){draw_menu_art(ctx,21+i,icons[i],0,0,160+i*240,104);draw_menu_art(ctx,26+i,237,0,0,248+i*240,136);}
	draw_menu_art(ctx,31,236,0,0,160+tab*240,104);
	draw_menu_text(ctx,32,7015+tab,310,140); draw_menu_text(ctx,33,7020+tab,310,220);
	if(tab==0){
		const int vals[]={o->unlimited,o->fast,o->radar};
		for(int i=0;i<3;++i){draw_menu_text(ctx,35+i,7025+i,64+i*240,544);draw_menu_art(ctx,38+i,244+i,11,vals[i],160+i*240,646);}
		if(g->selection<3)draw_menu_cursor(ctx,41,64+g->selection*240,646);
		else if(g->selection==7)draw_back_cursor(ctx,43);
	}else{
		draw_menu_art(ctx,38,244,11,o->plush[tab-1],160,646);
		if(g->selection!=7)draw_menu_cursor(ctx,41,64,646);
	}
	draw_menu_art(ctx,42,202,0,0,1167,646);
	if(g->selection==7)draw_back_cursor(ctx,43);
}

static void draw_vita_options_menu(CellGcmContextData *ctx, const Game *g) {
	draw_title_background(ctx,g->phase_ms);
	cellDbgFontPrintf(0.105f,0.07f,1.35f,0xffffffffu,"Vita Options");
	cellDbgFontPrintf(0.105f,0.22f,1.0f,0xffffffffu,"Panorama strength");
	cellDbgFontPrintf(0.48f,0.22f,1.0f,0xffffffffu,"%s",g->save.options.panorama_soft?"Soft":"Strong");
	cellDbgFontPrintf(0.105f,0.37f,1.0f,0xffffffffu,"Controls");
	cellDbgFontPrintf(0.105f,0.52f,1.0f,0xffffffffu,"Diagnostics");
	cellDbgFontPrintf(0.48f,0.52f,1.0f,0xffffffffu,"%s",g->diagnostics?"On":"Off");
	cellDbgFontPrintf(0.105f,0.89f,1.0f,0xffffffffu,"Back");
	cellDbgFontPrintf(0.08f,g->selection==VITA_BACK?0.89f:0.22f+0.15f*g->selection,1.0f,0xffffffffu,"> ");
}

static void draw_controls_menu(CellGcmContextData *ctx, const Game *g) {
	static const char *layout[] = {"Contextual","Classic","Custom"};
	draw_title_background(ctx,g->phase_ms);
	cellDbgFontPrintf(0.10f,0.06f,1.3f,0xffffffffu,"Controls");
	cellDbgFontPrintf(0.10f,0.15f,0.95f,0xffffffffu,"Layout");
	cellDbgFontPrintf(0.47f,0.15f,0.95f,0xffffffffu,"%s",layout[g->save.options.control_layout]);
	for(int i=0;i<CONTROL_ACTION_COUNT;++i)
		cellDbgFontPrintf(0.10f,0.22f+i*0.055f,0.78f,0xffffffffu,"%s: %s",
		                  game_control_action_name(i),
		                  g->binding_capture&&g->selection==CONTROLS_FIRST_ACTION+i
		                    ? "Press a button" : game_control_button_name(&g->save.options,i));
	cellDbgFontPrintf(0.10f,0.90f,0.85f,0xffffffffu,"Circle: Back   Cross: select   Left/Right: edit");
	cellDbgFontPrintf(0.08f,0.15f+(g->selection==0?0.0f:(g->selection-CONTROLS_FIRST_ACTION+1)*0.055f),0.8f,0xffffffffu,"> ");
}

static void draw_hud_sprite(CellGcmContextData *ctx, int quad, int handle, int x, int y);

static int read_custom_night_rgba(const char *path, u32 expected_w, u32 expected_h,
	                              u32 *width, u32 *height, unsigned char **pixels) {
	FILE *f = fopen(path, "rb");
	if (!f) return 0;
	unsigned char header[12];
	if (fread(header, 1, sizeof(header), f) != sizeof(header) ||
	    !fspi_header_valid(header)) {
		fclose(f);
		return 0;
	}
	u32 w = (u32)header[4] | ((u32)header[5] << 8);
	u32 h = (u32)header[6] | ((u32)header[7] << 8);
	if (!w || !h || (expected_w && w != expected_w) || (expected_h && h != expected_h)) {
		fclose(f);
		return 0;
	}
	size_t bytes = (size_t)w * h * 4;
	unsigned char *data = (unsigned char *)malloc(bytes);
	int ok = data && read_fspi_pixels(f, header, bytes, data);
	fclose(f);
	if (!ok) {
		free(data);
		return 0;
	}
	*width = w;
	*height = h;
	*pixels = data;
	return 1;
}

static int load_custom_night_cpu_art(void) {
	if (custom_night_art_state)
		return custom_night_art_state > 0;
	u32 width = 0, height = 0;
	char custom_night_path[128];
	snprintf(custom_night_path, sizeof(custom_night_path), "%s/ui/custom_night.rgba", data_root);
	if (!read_custom_night_rgba(custom_night_path, 960, 540,
	                            &width, &height, &custom_night_art_base))
		goto failed;
	custom_night_art_canvas = (unsigned char *)malloc((size_t)960 * 540 * 4);
	if (!custom_night_art_canvas)
		goto failed;
	for (int i = 0; i < 10; ++i) {
		char path[96];
		snprintf(path, sizeof(path), "%s/sprites/%04d.rgba", data_root, 556 + i);
		if (!read_custom_night_rgba(path, 0, 0, &custom_night_digits[i].width,
		                            &custom_night_digits[i].height,
		                            &custom_night_digits[i].rgba))
			goto failed;
	}
	custom_night_art_state = 1;
	return 1;

failed:
	free(custom_night_art_base);
	free(custom_night_art_canvas);
	custom_night_art_base = NULL;
	custom_night_art_canvas = NULL;
	for (int i = 0; i < 10; ++i) {
		free(custom_night_digits[i].rgba);
		memset(&custom_night_digits[i], 0, sizeof(custom_night_digits[i]));
	}
	custom_night_art_state = -1;
	RELEASE_LOG("  Custom Night art/digits could not be loaded\n");
	return 0;
}

static void composite_custom_night_digit(int handle, int x, int y) {
	CustomNightDigit *digit = &custom_night_digits[handle - 556];
	for (u32 sy = 0; sy < digit->height; ++sy) {
		int dy = y + (int)sy;
		if (dy < 0 || dy >= 540) continue;
		for (u32 sx = 0; sx < digit->width; ++sx) {
			int dx = x + (int)sx;
			if (dx < 0 || dx >= 960) continue;
			const unsigned char *src = digit->rgba + ((size_t)sy * digit->width + sx) * 4;
			unsigned char *dst = custom_night_art_canvas + ((size_t)dy * 960 + dx) * 4;
			unsigned sa = src[3];
			if (!sa) continue;
			if (sa == 255) {
				memcpy(dst, src, 4);
				continue;
			}
			unsigned da = dst[3], inv = 255 - sa;
			unsigned oa = sa + (da * inv + 127) / 255;
			if (!oa) continue;
			for (int c = 0; c < 3; ++c) {
				unsigned premultiplied = src[c] * sa +
					                         (dst[c] * da * inv + 127) / 255;
				dst[c] = (unsigned char)((premultiplied + oa / 2) / oa);
			}
			dst[3] = (unsigned char)oa;
		}
	}
}

static void outline_custom_night_portrait(int selection) {
	if (selection < 0 || selection >= 4)
		return;
	/* Scene 15 portrait anchors are 96 + 296*n at y=187. The prepared
	 * portrait sprites are 150x150, displayed at those 0.75-scaled anchors. */
	int x0 = (96 + selection * 296) * 3 / 4;
	int y0 = 2 + 187 * 3 / 4;
	int x1 = x0 + 150, y1 = y0 + 150;
	const unsigned char yellow[4] = {255, 242, 0, 255};
	for (int thickness = 0; thickness < 2; ++thickness) {
		for (int x = x0; x < x1; ++x) {
			memcpy(custom_night_art_canvas + ((size_t)(y0 + thickness) * 960 + x) * 4,
			       yellow, 4);
			memcpy(custom_night_art_canvas + ((size_t)(y1 - 1 - thickness) * 960 + x) * 4,
			       yellow, 4);
		}
		for (int y = y0; y < y1; ++y) {
			memcpy(custom_night_art_canvas + ((size_t)y * 960 + x0 + thickness) * 4,
			       yellow, 4);
			memcpy(custom_night_art_canvas + ((size_t)y * 960 + x1 - 1 - thickness) * 4,
			       yellow, 4);
		}
	}
}

static void upload_custom_night_art(CellGcmContextData *ctx, const Game *g) {
	int changed = !custom_night_art_active;
	for (int i = 0; i < 4; ++i)
		if (custom_night_values[i] != g->save.custom[i]) changed = 1;
	if (custom_night_selection != g->selection) changed = 1;
	if (!changed || !load_custom_night_cpu_art())
		return;
	memcpy(custom_night_art_canvas, custom_night_art_base, (size_t)960 * 540 * 4);
	for (int i = 0; i < 4; ++i) {
		int value = g->save.custom[i];
		if (value < 0) value = 0;
		if (value > 20) value = 20;
		int count = value >= 10 ? 2 : 1;
		int center = 196 + i * 296;
		float pen_x = center * 0.75f - count * 35.0f * 0.75f * 0.5f;
		int y = (int)(2.0f + (496.0f - 75.0f * 0.5f) * 0.75f + 0.5f);
		int tens = value / 10, ones = value % 10;
		int handles[2] = {count == 2 ? 556 + tens : 556 + ones, 556 + ones};
		for (int d = 0; d < count; ++d) {
			int x = (int)(pen_x + 0.5f);
			composite_custom_night_digit(handles[d], x, y);
			pen_x += 35.0f * 0.75f;
		}
		custom_night_values[i] = g->save.custom[i];
	}
	outline_custom_night_portrait(g->selection);
	custom_night_selection = g->selection;
	/* The texturing still uses the single office allocation; wait only when
	 * entering or changing a value, never every rendered frame. */
	cellGcmFinish(ctx, 1);
	for (u32 y = 0; y < 540; ++y) {
		u32 *dst = (u32 *)((unsigned char *)texture_pixels + (size_t)y * texture_pitch);
		for (u32 x = 0; x < 960; ++x) {
			const unsigned char *src = custom_night_art_canvas + ((size_t)y * 960 + x) * 4;
			dst[x] = ((u32)src[3] << 24) | ((u32)src[0] << 16) |
			         ((u32)src[1] << 8) | src[2];
		}
	}
	custom_night_art_active = 1;
}

static void draw_custom_night(CellGcmContextData *ctx, const Game *g) {
	/* Android scene 15 uses its own black canvas; do not draw the animated
	 * Freddy/static title-menu background underneath this page. */
	upload_custom_night_art(ctx, g);
	if (custom_night_art_active) {
		SceneTexture art = {-2000, 960, 540, texture_pitch, texture_offset};
		write_quad(vertex_buffer[g_frame_index] + 4 * SCENE_VERTEX_STRIDE,
		           0, 2, 960, 542, 1.0f);
		quad_vertex_count[4] = 4;
		bind_scene_texture(ctx, &art);
		cellGcmSetBlendEnable(ctx, CELL_GCM_TRUE);
		cellGcmSetBlendEquation(ctx, CELL_GCM_FUNC_ADD, CELL_GCM_FUNC_ADD);
		cellGcmSetBlendFunc(ctx, CELL_GCM_SRC_ALPHA, CELL_GCM_ONE_MINUS_SRC_ALPHA,
		                    CELL_GCM_ONE, CELL_GCM_ONE_MINUS_SRC_ALPHA);
		rsxDrawVertexArray(ctx, GCM_TYPE_TRIANGLE_STRIP, 4 * SCENE_VERTEX_STRIDE,
		                   quad_vertex_count[4]);
	}
	/* Character selection is the yellow portrait border. The source cursor is
	 * only used for the Ready and Back controls. */
	if (g->selection >= 4) {
		int object = g->selection == 4 ? 181 : 202;
		int x = g->selection == 4 ? 640 : 1167;
		const ImageDef *button = scene_image(scene_art(object, 0, 0));
		draw_menu_cursor(ctx, 5, x - (button ? button->hotspot_x : 0), 646);
	}
}

static void draw_hud_sprite(CellGcmContextData *ctx, int quad, int handle, int x, int y);

static int upload_dynamic_camera_feed(CellGcmContextData *ctx, int handle) {
	if (camera_dynamic_active && camera_dynamic_handle == handle)
		return 1;
	if (!texture_pixels || !office_background_backup || !texture_width || !texture_height)
		return 0;
	char path[96];
	int file_handle = canonical_sprite_handle(handle);
	snprintf(path, sizeof(path), "%s/sprites/%04d.rgba", data_root, file_handle);
	FILE *f = fopen(path, "rb");
	if (!f) {
		RELEASE_LOG("  dynamic camera image %04d missing\n", handle);
		return 0;
	}
	unsigned char header[12];
	if (fread(header, 1, sizeof(header), f) != sizeof(header) || !fspi_header_valid(header)) {
		fclose(f);
		RELEASE_LOG("  dynamic camera image %04d has invalid header\n", handle);
		return 0;
	}
	u32 width = (u32)header[4] | ((u32)header[5] << 8);
	u32 height = (u32)header[6] | ((u32)header[7] << 8);
	if (!width || !height || width > texture_width || height > texture_height ||
	    width > 4096 || height > 2048) {
		fclose(f);
		RELEASE_LOG("  dynamic camera image %04d dimensions unsupported: %ux%u\n",
		       handle, width, height);
		return 0;
	}
	size_t bytes = (size_t)width * height * 4;
	unsigned char *rgba = (unsigned char *)malloc(bytes);
	if (!rgba || !read_fspi_pixels(f, header, bytes, rgba)) {
		free(rgba);
		fclose(f);
		RELEASE_LOG("  dynamic camera image %04d decode failed\n", handle);
		return 0;
	}
	fclose(f);
	/* The office background and this camera image share one RSX allocation.
	 * Wait for any prior office/camera draw before replacing its pixels. */
	cellGcmFinish(ctx, 1);
	memset(texture_pixels, 0, (size_t)texture_pitch * texture_height);
	for (u32 y = 0; y < height; ++y) {
		u32 *dst = (u32 *)((unsigned char *)texture_pixels + (size_t)y * texture_pitch);
		for (u32 x = 0; x < width; ++x) {
			const unsigned char *src = rgba + ((size_t)y * width + x) * 4;
			dst[x] = ((u32)src[3] << 24) | ((u32)src[0] << 16) |
			         ((u32)src[1] << 8) | src[2];
		}
	}
	free(rgba);
	cellGcmFlush(ctx);
	camera_dynamic_handle = handle;
	camera_dynamic_active = 1;
	RELEASE_LOG("  dynamic camera image %04d uploaded (%ux%u)\n", handle, width, height);
	return 1;
}

static void draw_camera_monitor(CellGcmContextData *ctx, const Game *game) {
	int feeds[3], count = game_camera_feeds(game, feeds);
	int source_handle, texture_handle;
	if (game_camera_view(game) == 3 && game->fox == 4) {
		int frames = scene_art_count(51, 51);
		int frame = (int)(game->fox_ms * 39u / 1000u);
		if (frames > 0 && frame >= frames) frame = frames - 1;
		source_handle = frames > 0 ? scene_art(51, 51, frame) : -1;
		texture_handle = source_handle > 265 && source_handle <= 297
		               ? 8000 + source_handle : source_handle;
	} else {
		source_handle = scene_art(51, feeds[0], 0);
		if (!scene_texture(source_handle) && count > 1)
			source_handle = scene_art(51, feeds[1], 0);
		texture_handle = source_handle;
	}
	const SceneTexture *feed = scene_texture(texture_handle);
	if (feed && game_camera_view(game) != 6) {
		int pan = game_camera_pan(game);
		/* Match the Vita path: draw the full 1600x720 source at 0.75x
		 * and pan its position; the viewport clips the overhanging edges. */
		update_flat_sprite_quad(0, source_handle, 0, 0, pan);
		bind_scene_texture(ctx, feed);
		rsxDrawVertexArray(ctx, GCM_TYPE_TRIANGLE_STRIP, 0, quad_vertex_count[0]);
	} else if (game_camera_view(game) != 6 && source_handle >= 0) {
		/* Missing startup-resident feeds still get drawn from the package. This
		 * includes brief character/twitch frames that otherwise fell through to
		 * the blue-gray clear color on real RSX memory limits. */
		int pan = game_camera_pan(game);
		update_flat_sprite_quad(0, source_handle, 0, 0, pan);
		if (upload_dynamic_camera_feed(ctx, source_handle)) {
			const ImageDef *image = scene_image(source_handle);
			if (image) {
				for (int i = 0; i < 4; ++i) {
					vertex_buffer[g_frame_index][i].uv[0] *= (float)image->width / texture_width;
					vertex_buffer[g_frame_index][i].uv[1] *= (float)image->height / texture_height;
				}
				bind_texture(ctx);
				cellGcmSetBlendEnable(ctx, CELL_GCM_FALSE);
				rsxDrawVertexArray(ctx, GCM_TYPE_TRIANGLE_STRIP, 0, quad_vertex_count[0]);
			}
		}
	}
	int static_handle = scene_art(9, 0, (game->elapsed / 22) % scene_art_count(9, 0));
	const SceneTexture *noise = scene_texture(-1000 - static_handle);
	if (noise) {
		update_screen_quad(21);
		draw_scene_sprite(ctx, 21, noise->handle);
		if (game->static_ms || game->camera_cut_ms)
			draw_scene_sprite(ctx, 21, noise->handle);
	}
	int map = scene_art(50, 0, 0);
	update_flat_sprite_quad(7, map, 92, 76, 0);
	draw_scene_sprite(ctx, 7, map);
	for (int camera = 0; camera < 11; ++camera) {
		int object = camera_map[camera].object;
		int animation = camera == game->camera ? 12 : 0;
		int frame = animation ? (int)(((game->elapsed - game->camera_selected_ms) * 3u * 60u / 100000u) %
		                              (unsigned)(scene_art_count(object, animation) ? scene_art_count(object, animation) : 1)) : 0;
		int icon = scene_art(object, animation, frame);
		int quad = 8 + camera;
		update_flat_sprite_quad(quad, icon, camera_map[camera].x, camera_map[camera].y, 0);
		draw_scene_sprite(ctx, quad, icon);
	}
	int label = scene_art(87, camera_map[game->camera].label, 0);
	update_flat_sprite_quad(19, label, 832, 292, 0);
	draw_scene_sprite(ctx, 19, label);
	int frame = scene_art(74, 0, 0);
	update_flat_sprite_quad(20, frame, 848, 313, 0);
	draw_scene_sprite(ctx, 20, frame);
	if (game->camera_cut_ms) {
		int cut_frame = (int)((CAMERA_CUT_MS - game->camera_cut_ms) * CAMERA_CUT_FPS / 1000);
		if (cut_frame >= CAMERA_CUT_FRAMES) cut_frame = CAMERA_CUT_FRAMES - 1;
		int cut = scene_art(53, 0, cut_frame);
		const ImageDef *im = scene_image(cut);
		if (im) {
			write_quad(vertex_buffer[g_frame_index] + 38 * SCENE_VERTEX_STRIDE,
			           0, 2 - im->hotspot_y * 0.75f, 960, 2 + (im->height - im->hotspot_y) * 0.75f, 1.0f);
			quad_vertex_count[38] = 4;
			draw_scene_sprite(ctx, 38, cut);
		}
	}
	static const float border_rects[4][4] = {
		{12,14,935.25f,1.5f}, {12,528.5f,935.25f,1.5f},
		{12,14,1.5f,516}, {945.75f,14,1.5f,516}
	};
	for (int i = 0; i < 4; ++i) {
		const float *r = border_rects[i];
		write_quad(vertex_buffer[g_frame_index] + (39 + i) * SCENE_VERTEX_STRIDE,
		           r[0], r[1], r[0] + r[2], r[1] + r[3], 1.0f);
		quad_vertex_count[39 + i] = 4;
		draw_scene_sprite(ctx, 39 + i, 120);
	}
	if (game->camera == 9)
		draw_hud_sprite(ctx, 43, scene_art(86, 0, 0), 384, 69);
	unsigned screen_age = game->elapsed - game->monitor_opened_ms;
	int dot = scene_art(130, 0, (screen_age * 3u / 2500u) %
	                    (unsigned)(scene_art_count(130, 0) ? scene_art_count(130, 0) : 1));
	draw_hud_sprite(ctx, 44, dot, 1028, 657);
	if (game->save.options.radar) {
		/* Flush the screen-age dot before reusing its quad, then reuse four
		 * actor-specific quads serially across the eleven camera nodes. */
		cellGcmFinish(ctx, 1);
		const int positions[] = {game->position[0], game->position[1], game->position[2],
		                         game->fox < 4 ? 85 : 77};
		for (int camera = 0; camera < 11; ++camera) {
			int count = 0;
			for (int actor = 0; actor < 4; ++actor)
				count += positions[actor] == camera_map[camera].object;
			int rank = 0;
			for (int actor = 0; actor < 4; ++actor) {
				if (positions[actor] != camera_map[camera].object) continue;
				/* Reuse an actor quad only after its draw has completed. */
				int offset_y = (rank * 18) - ((count - 1) * 9);
				int marker_quad = 44 + actor;
				draw_hud_sprite(ctx, marker_quad, scene_art(136, 12 + actor, 0),
				                camera_map[camera].x - 16,
				                camera_map[camera].y - 8 + offset_y);
				cellGcmFinish(ctx, 1);
				++rank;
			}
		}
	}
}

static void draw_monitor_transition(CellGcmContextData *ctx, const Game *game) {
	int object = game->monitor ? 69 : 73;
	int count = scene_art_count(object, 0);
	if (!count)
		return;
	SpriteTween tween = sprite_tween(game->monitor_ms, (unsigned)count, MONITOR_FPS);
	int first = scene_art(object, 0, tween.frame);
	int next = scene_art(object, 0, tween.next);
	const ImageDef *a = scene_image(first), *b = scene_image(next);
	if (!a || !b)
		return;
	float hotspot_x = a->hotspot_x + (b->hotspot_x - a->hotspot_x) * tween.fraction;
	float hotspot_y = a->hotspot_y + (b->hotspot_y - a->hotspot_y) * tween.fraction;
	float width = a->width + (b->width - a->width) * tween.fraction;
	float height = a->height + (b->height - a->height) * tween.fraction;
	float x0 = -hotspot_x * 0.75f;
	float y0 = 2.0f - hotspot_y * 0.75f;
	float x1 = x0 + width * 0.75f;
	float y1 = y0 + height * 0.75f;
	write_quad(vertex_buffer[g_frame_index] + 22 * SCENE_VERTEX_STRIDE, x0, y0, x1, y1, 1.0f);
	quad_vertex_count[22] = 4;
	draw_scene_sprite(ctx, 22, first);
	if (next != first && tween.fraction > 0.0f) {
		write_quad(vertex_buffer[g_frame_index] + 23 * SCENE_VERTEX_STRIDE, x0, y0, x1, y1, tween.fraction);
		quad_vertex_count[23] = 4;
		draw_scene_sprite(ctx, 23, next);
	}
}

static void draw_hud_sprite(CellGcmContextData *ctx, int quad, int handle, int x, int y) {
	const ImageDef *im = scene_image(handle);
	if (!im || !scene_texture(handle))
		return;
	float x0 = (x - im->hotspot_x) * 0.75f;
	float y0 = 2.0f + (y - im->hotspot_y) * 0.75f;
	update_warped_quad(quad, x0, y0, x0 + im->width * 0.75f,
			   y0 + im->height * 0.75f, PANORAMA_OFF, 0);
	draw_scene_sprite(ctx, quad, handle);
}

static void draw_hud_art(CellGcmContextData *ctx, int quad, int object, int x, int y) {
	draw_hud_sprite(ctx, quad, scene_art(object, 0, 0), x, y);
}

static void draw_hud_image(CellGcmContextData *ctx, int quad, int handle, float x, float y) {
	const ImageDef *im = scene_image(handle);
	if (!im || !scene_texture(handle))
		return;
	update_warped_quad(quad, x, y, x + im->width * 0.75f, y + im->height * 0.75f,
			   PANORAMA_OFF, 0);
	draw_scene_sprite(ctx, quad, handle);
}

static int hud_number_width(int value, const int digits[10]) {
	int width = 0;
	do {
		const ImageDef *im = scene_image(digits[value % 10]);
		if (im) width += im->width;
		value /= 10;
	} while (value);
	return width;
}

static void draw_hud_number(CellGcmContextData *ctx, int *quad, int value,
			   const int digits[10], int right, int bottom) {
	do {
		int handle = digits[value % 10];
		const ImageDef *im = scene_image(handle);
		if (im) {
			right -= im->width;
		draw_hud_image(ctx, (*quad)++, handle, right * 0.75f,
				2.0f + (bottom - im->height) * 0.75f);
		}
		value /= 10;
	} while (value);
}

static void draw_game_hud(CellGcmContextData *ctx, const Game *game) {
	static const int power_digits[10] = {52, 81, 82, 84, 85, 86, 87, 123, 128, 146};
	static const int clock_digits[10] = {249, 252, 253, 254, 255, 256, 257, 258, 259, 260};
	static const int night_digits[10] = {589, 588, 595, 596, 597, 598, 599, 600, 601, 602};
	static const int usage_images[5] = {212, 213, 214, 456, 455};
	/* Values can lose a digit (100 -> 99, 12 -> 1); retire last frame's
	 * unused digit quads so stale glyphs cannot keep the old reading visible. */
	for (int i = 24; i < SCENE_QUAD_COUNT; ++i)
		quad_vertex_count[i] = 0;
	int q = 24;
	int power = game->power / 10;
	int right = 182 + hud_number_width(power, power_digits);
	draw_hud_art(ctx, q++, 89, 106, 638);
	draw_hud_number(ctx, &q, power, power_digits, right, 646);
	draw_hud_sprite(ctx, q++, 204, right + 3, 645);
	draw_hud_art(ctx, q++, 88, 74, 674);
	int usage = game->usage < 1 ? 0 : game->usage > 5 ? 4 : game->usage - 1;
	draw_hud_image(ctx, q++, usage_images[usage], 90, 494.75f);
	draw_hud_number(ctx, &q, game->phase == G_WIN ? 5 : game->hour ? game->hour : 12,
			clock_digits, 1185, 59);
	draw_hud_art(ctx, q++, 106, 1198, 31);
	draw_hud_art(ctx, q++, 115, 754, 74);
	draw_hud_number(ctx, &q, game->night, night_digits, 1237, 89);
	if (!game->monitor_ms && !game->monitor_button_held)
		draw_hud_art(ctx, q++, 113, 554, 668);
	if (game_phone_mute_prompt_visible(game))
		draw_hud_art(ctx, q++, 119, 87, 37);
}

static void init_debug_font(void) {
	size_t bytes = CELL_DBGFONT_FRAGMENT_SIZE + CELL_DBGFONT_TEXTURE_SIZE +
	               1024 * CELL_DBGFONT_VERTEX_SIZE;
	void *buffer = local_align(128, (u32)bytes);
	CellDbgFontConfigGcm cfg = {0};
	cfg.localBufAddr = (sys_addr_t)(uintptr_t)buffer;
	cfg.localBufSize = (uint32_t)bytes;
	cfg.option = CELL_DBGFONT_VERTEX_LOCAL | CELL_DBGFONT_TEXTURE_LOCAL;
	int32_t rc = cellDbgFontInitGcm(&cfg);
	debug_font_ready = rc == CELL_OK;
	RELEASE_LOG("  debug HUD init: 0x%08x\n", (unsigned)rc);
}

static void draw_debug_status(const Game *game) {
	const char *prompt = "D-pad: pan preview   Cross: advance";
	if (game->phase == G_WARNING)
		prompt = "Warning   Cross: continue";
	else if (game->phase == G_TITLE)
		prompt = "Title   Cross: New Game";
	else if (game->phase == G_CONFIRM_NEW)
		prompt = "Confirm New Game   Up: Yes   Cross: select";
	else if (game->phase == G_NEWSPAPER)
		prompt = "Starting Night 1...";
	else if (game->phase == G_INTRO)
		prompt = "Night 1   Starting shift...";
	else if (game->phase == G_PLAY)
		prompt = "Night 1   D-pad: look   R1: door   Square: light   Cross: monitor";
	if (game->phase == G_PLAY && game->monitor)
		prompt = "Monitor   D-pad: change camera   Cross: close monitor";
	if (!debug_font_ready || game->phase == G_PLAY || game->phase == G_OUTAGE ||
	    game->phase == G_SCARE || game->phase == G_WIN)
		return;
	if (game->phase == G_CUSTOM)
		return;
	if (game->diagnostics) {
		cellDbgFontPrintf(0.025f, 0.025f, 0.90f, 0xffffffffu,
		                  "FNAF 1 PS3  |  phase %d  night %d  hour %d  power %d",
		                  game->phase, game->night, game->hour, game->power);
		cellDbgFontPrintf(0.025f, 0.075f, 0.78f, 0xffffd080u, "%s", prompt);
	}
	if (game->phase == G_PAUSE) {
		if (game->pause_action) {
			cellDbgFontPrintf(0.32f, 0.30f, 1.15f, 0xffffffffu,
			                  game->pause_action == PAUSE_EXIT ? "Exit application?" : "Return to title?");
			cellDbgFontPrintf(0.32f, 0.36f, 0.90f, 0xffdddddd, "Your current night will be lost.");
			cellDbgFontPrintf(0.32f, 0.45f, 0.95f, game->selection ? 0xffaaaaaau : 0xffffd080u,
			                  "%s Cancel", game->selection ? "  " : "> ");
			cellDbgFontPrintf(0.32f, 0.51f, 0.95f, game->selection ? 0xffffd080u : 0xffaaaaaau,
			                  "%s %s", game->selection ? "> " : "  ",
			                  game->pause_action == PAUSE_EXIT ? "Exit application" : "Return to title");
		} else {
			static const char *items[] = {"Resume", "Options", "Return to title", "Exit application"};
			cellDbgFontPrintf(0.34f, 0.29f, 1.25f, 0xffffffffu, "Paused");
			for (int i = 0; i < PAUSE_COUNT; ++i)
				cellDbgFontPrintf(0.34f, 0.38f + i * 0.055f, 1.0f,
				                  i == game->selection ? 0xffffd080u : 0xffbbbbbb,
				                  "%s %s", i == game->selection ? ">" : " ", items[i]);
		}
	}
	if (game->phase == G_PLAY && game->monitor)
		cellDbgFontPrintf(0.025f, 0.12f, 0.70f, 0xffb0d0ffu,
		                  "Camera %02d  feed pan %03d", game->camera + 1,
		                  game_camera_pan(game));
	cellDbgFontDrawGcm();
}

static void program_exit(CellGcmContextData *ctx) {
	cellGcmFinish(ctx, 1);
	u32 last = *(volatile u32 *)cellGcmGetLabelAddress(LABEL_PREPARED_BUFFER_OFFSET) >> 8;
	while (g_buffer_on_display != last) usleep(1000);
}

/* Keep the compact profile below the active game-data root so the installed
 * package and RPCS3 app_home build both use a writable path. Write to a sibling
 * temporary file and rename only after the checksummed record is flushed. */
static char game_save_path[128] = "/app_home/fnaf1/save.dat";
static char game_save_temp_path[128] = "/app_home/fnaf1/save.tmp";
static char game_save_backup_path[128] = "/app_home/fnaf1/save.bak";
enum { GAME_SAVE_BYTES = 128 };

static void init_game_save_paths(void) {
	snprintf(game_save_path, sizeof(game_save_path), "%s/save.dat", data_root);
	snprintf(game_save_temp_path, sizeof(game_save_temp_path), "%s/save.tmp", data_root);
	snprintf(game_save_backup_path, sizeof(game_save_backup_path), "%s/save.bak", data_root);
	RELEASE_LOG("  save path: %s\n", game_save_path);
}

static int read_game_save(const char *path, GameSave *save) {
	FILE *file = fopen(path, "rb");
	if (!file)
		return -1;
	unsigned char bytes[GAME_SAVE_BYTES];
	size_t count = fread(bytes, 1, sizeof(bytes), file);
	int trailing_data = fgetc(file);
	int read_error = ferror(file);
	fclose(file);
	if (count == sizeof(bytes) && trailing_data == EOF && !read_error &&
	    game_decode_save(save, bytes) == 0)
		return 0;
	return -1;
}

static void load_game_save(GameSave *save, unsigned char last_saved[GAME_SAVE_BYTES]) {
	game_defaults(save);
	if (read_game_save(game_save_path, save) == 0) {
		game_encode_save(save, last_saved);
		RELEASE_LOG("  save: loaded profile (night %d, unlocked %d, stars %d)\n",
		       save->next_night, save->unlocked, save->stars);
		return;
	}
	/* Recover the previous complete record if the app stopped between moving
	 * the current save aside and promoting the newly flushed temporary file. */
	if (read_game_save(game_save_backup_path, save) == 0) {
		remove(game_save_path);
		if (rename(game_save_backup_path, game_save_path) == 0)
			RELEASE_LOG("  save: recovered profile from backup\n");
		else
			RELEASE_LOG("  save: loaded backup profile; recovery rename deferred\n");
		game_encode_save(save, last_saved);
		return;
	}
	/* Keep a damaged or incompatible file intact for diagnosis. Defaults will
	 * be written the next time the user changes a saved value. */
	game_defaults(save);
	game_encode_save(save, last_saved);
	RELEASE_LOG("  save: no valid profile; using defaults\n");
}

static int write_game_save(const unsigned char bytes[GAME_SAVE_BYTES]) {
	FILE *file = fopen(game_save_temp_path, "wb");
	if (!file)
		return -1;
	int ok = fwrite(bytes, 1, GAME_SAVE_BYTES, file) == GAME_SAVE_BYTES;
	if (fflush(file) != 0)
		ok = 0;
	if (fclose(file) != 0)
		ok = 0;
	if (!ok) {
		remove(game_save_temp_path);
		return -1;
	}
	/* PS3's C library does not reliably replace an existing destination with
	 * rename(). Keep the previous complete record as a rollback copy while
	 * promoting the flushed temporary record. */
	int had_existing = 0;
	FILE *existing = fopen(game_save_path, "rb");
	if (existing) {
		fclose(existing);
		remove(game_save_backup_path);
		if (rename(game_save_path, game_save_backup_path) != 0) {
			remove(game_save_temp_path);
			return -1;
		}
		had_existing = 1;
	} else if (errno != ENOENT) {
		remove(game_save_temp_path);
		return -1;
	}
	if (rename(game_save_temp_path, game_save_path) != 0) {
		if (had_existing)
			rename(game_save_backup_path, game_save_path);
		remove(game_save_temp_path);
		return -1;
	}
	remove(game_save_backup_path);
	return 0;
}

static void persist_game_save(Game *game, unsigned char last_saved[GAME_SAVE_BYTES],
			      uint64_t now_us, int force) {
	static uint64_t retry_after_us;
	if (!game->dirty)
		return;
	unsigned char bytes[GAME_SAVE_BYTES];
	game_encode_save(&game->save, bytes);
	if (!memcmp(bytes, last_saved, sizeof(bytes))) {
		game->dirty = 0;
		return;
	}
	if (!force && now_us < retry_after_us)
		return;
	if (write_game_save(bytes) == 0) {
		memcpy(last_saved, bytes, sizeof(bytes));
		game->dirty = 0;
		retry_after_us = 0;
		RELEASE_LOG("  save: profile written\n");
	} else {
		retry_after_us = now_us + 2000000;
		RELEASE_LOG("  save: could not write %s (errno %d)\n", game_save_path, errno);
	}
}

int main(int argc, const char **argv) {
	(void)argc; (void)argv;
	RELEASE_LOG("fnaf1_ps3: RSX + controller + game-core frontend\n");
	RELEASE_LOG("  build=dual-profile-audio2 title=" FNAF_APP_ID "\n");

	sys_addr_t           host_addr = 0;
	CellGcmContextData *ctx;
	/* LV2 pages, not the sbrk heap (see gcm_host_buffer.h).  Never freed after
	 * GCM init — the RSX may still fetch commands from it; process exit
	 * reclaims it. */
	if (gcm_host_buffer_alloc(HOST_SIZE, &host_addr) != 0) {
		RELEASE_LOG("  gcm_host_buffer_alloc(%d MiB) failed\n", HOST_SIZE / (1024 * 1024));
		return 1;
	}
	if (cellGcmInit(CB_SIZE, HOST_SIZE, (void *)(uintptr_t)host_addr) != 0) { return 1; }
	if (!init_display())                                                  { return 1; }
	ctx = CELL_GCM_CURRENT;
	/* Use the last 18 MiB only if it is mapped contiguously and clear of
	 * the command FIFO. Leave the single-bank path available otherwise. */
	const uintptr_t start = (uintptr_t)host_addr + HOST_SIZE - BONNIE_BYTES;
	u32 last_offset;
	if ((uintptr_t)ctx->end < start && start >= (uintptr_t)host_addr + CB_SIZE &&
	    !cellGcmAddressToOffset((void *)start, &bonnie_offset) &&
	    !cellGcmAddressToOffset((void *)(start + BONNIE_BYTES - 128), &last_offset) &&
	    last_offset == bonnie_offset + BONNIE_BYTES - 128)
		bonnie_bank = (unsigned char *)start;
	RELEASE_LOG("  Bonnie mapped bank bytes=%u\n", bonnie_bank ? BONNIE_BYTES : 0u);
	const uintptr_t tail = (uintptr_t)host_addr + HOST_SIZE - FREDDY_TAIL_BYTES;
	if (bonnie_bank && (uintptr_t)ctx->end < tail && tail >= (uintptr_t)host_addr + CB_SIZE &&
	    !cellGcmAddressToOffset((void *)tail, &freddy_offset) &&
	    last_offset == freddy_offset + FREDDY_TAIL_BYTES - 128)
		freddy_tail = (unsigned char *)tail;
	RELEASE_LOG("  Freddy mapped tail bytes=%u\n", freddy_tail ? FREDDY_TAIL_BYTES : 0u);
	const uintptr_t indexed_start = (uintptr_t)host_addr + HOST_SIZE - INDEX_HOST_BYTES;
	if (bonnie_bank && (uintptr_t)ctx->end < indexed_start &&
	    indexed_start >= (uintptr_t)host_addr + CB_SIZE &&
	    !cellGcmAddressToOffset((void *)indexed_start, &indexed_host_offset) &&
	    last_offset == indexed_host_offset + INDEX_HOST_BYTES - 128)
		indexed_host = (unsigned char *)indexed_start;
	RELEASE_LOG("  RSX up at %ux%u\n", display_width, display_height);

	ioPadInit(7);
	cellSysutilRegisterCallback(0, on_sysutil_event, NULL);

	init_shaders();
	init_data_root();
	ps3_audio_set_data_root(data_root);
	init_game_save_paths();
	/* Reserve the sequence before other PPU allocations fragment the heap. */
	foxy_cache_pool = (unsigned char *)memalign(128, FOXY_CACHE_BYTES);
	RELEASE_LOG("  Foxy cropped cache reservation: %u bytes %s\n",
	       (unsigned)FOXY_CACHE_BYTES, foxy_cache_pool ? "ready" : "unavailable");
	init_texture();
	init_scare_texture();

	if (texture_pixels && !office_background_backup) {
		size_t bytes = (size_t)texture_pitch * texture_height;
		office_background_backup = (unsigned char *)malloc(bytes);
		if (office_background_backup)
			memcpy(office_background_backup, texture_pixels, bytes);
	}
	init_scene_textures();
	init_geometry();
	init_caption_bank();
	init_debug_font();
	u32 available = g_local_mem_heap < g_local_mem_end ? g_local_mem_end - g_local_mem_heap : 0;
	indexed_enabled = indexed_program && indexed_host && available >= INDEX_LOCAL_BYTES + 1024u * 1024u;
	u32 bank_size = indexed_enabled ? INDEX_LOCAL_BYTES : SCARE_BANK_BYTES;
	if (available >= bank_size + 1024u * 1024u) {
		scare_bank = local_align(128, bank_size);
		if (cellGcmAddressToOffset(scare_bank, &scare_bank_offset)) scare_bank = NULL;
	}
	if (!scare_bank) indexed_enabled = 0;
	RELEASE_LOG("  Scare RSX bank bytes=%u indexed_host=%u\n", scare_bank ? bank_size : 0u,
	       indexed_enabled ? INDEX_HOST_BYTES : 0u);

	/* Push the VP literal-pool slots (e.g. c[467] = [0,1,0,0] for the
	 * `float4(x, y, 0, 1)` position output) into the const bank exactly
	 * once, before the first draw.  These are immutable shader literals;
	 * binding the program every frame does not need to re-upload them. */
	cellGcmCgUploadInternalConsts(ctx, vpo);

	set_draw_env(ctx);
	set_render_state(ctx);
	set_render_target(ctx, g_frame_index);
	cellGcmSetWriteCommandLabel(ctx, LABEL_BUFFER_STATUS_OFFSET + g_frame_index, BUFFER_BUSY);

	GameSave save;
	Game game;
	unsigned char last_saved[GAME_SAVE_BYTES];
	load_game_save(&save, last_saved);
	game_init(&game, &save, 0x46534e31u);
	(void)ps3_audio_init();
	ps3_audio_dispatch_game(&game);
	/* Begin decoding at the title screen so the first scare can use the cache. */
	request_scare(ctx, 3, 0);
	start_indexed_cache(ctx);
	if (!indexed_enabled && bonnie_bank && scare_bank) request_scare(ctx, 2, 0);
	apply_display_mode(game.save.options.display);
	office_panorama = game.save.options.perspective
			? (game.save.options.panorama_soft ? PANORAMA_SOFT : PANORAMA_STRONG)
			: PANORAMA_OFF;
	unsigned prev_actions[MAX_PADS] = {0};
	padData current_pad[MAX_PADS] = {0};
	int preview_pan = 160;
	int       frame = 0;
	int       last_phase = -1;
	uint64_t reveal_peak = 0, attack_peak = 0, static_peak = 0;
	int attack_id = -1;
	int waiting_freddy = 0;
	unsigned freddy_wait_ms = 0;
	int       rumbling = 0;
	uint64_t sim_last_us = sys_time_get_system_time();
	uint64_t sim_sub_ms_us = 0;
	unsigned sim_accum_ms = 0;

	RELEASE_LOG("  running: Cross advances; d-pad navigates\n");
	while (!g_exit_request) {
		cellSysutilCheckCallback();
		if (loading_killer >= 0 && __atomic_load_n(&scare_loader_done, __ATOMIC_ACQUIRE))
			finish_scare_load();
		if (game.phase == G_TITLE || game.phase == G_INTRO || game.phase == G_NEWSPAPER)
			start_indexed_cache(ctx);
		unsigned frame_held = 0;

		padInfo padinfo;
		ioPadGetInfo(&padinfo);
		for (int i = 0; i < MAX_PADS; i++) {
			if (padinfo.status[i]) {
				padData changed = {0};
				if (ioPadGetData(i, &changed) == 0 && changed.len)
					current_pad[i] = changed;
				padData paddata = current_pad[i];
				unsigned held = 0;
				if (paddata.BTN_UP) held |= IN_UP;
				if (paddata.BTN_DOWN) held |= IN_DOWN;
				if (paddata.BTN_LEFT) held |= IN_LEFT;
				if (paddata.BTN_RIGHT) held |= IN_RIGHT;
				if (paddata.BTN_CROSS)
					held |= game.phase == G_PLAY ? IN_DIRECT_MONITOR : IN_OK;
				if (paddata.BTN_CIRCLE) held |= IN_BACK;
				if (paddata.BTN_R1) held |= IN_R;
				if (paddata.BTN_L1) held |= IN_L;
				if (paddata.BTN_SQUARE) held |= IN_LIGHT;
				if (paddata.BTN_TRIANGLE) held |= IN_DIRECT_MUTE;
				unsigned pressed = held & ~prev_actions[i];
				frame_held |= held;
				if (pressed && game.phase != G_SCARE)
					RELEASE_LOG("  pad press phase=%d buttons=0x%x\n", game.phase, pressed);
				int left_x = (int)(paddata.ANA_L_H & 0xffu);
				int analog_x = left_x - 128;
				if (analog_x > -14 && analog_x < 14) {
					analog_x = 0;
				} else if (analog_x < 0) {
					analog_x = (analog_x + 14) * 127 / 114;
				} else {
					analog_x = (analog_x - 14) * 127 / 113;
				}
				game_input(&game, pressed, held, analog_x);
				if (game.quit)
					g_exit_request = 1;
				prev_actions[i] = held;
			}
		}
		if (!waiting_freddy) ps3_audio_dispatch_game(&game);
		/* Drive the reference's 20 ms fixed simulation step from wall time.
		 * Ticking 16 ms once per rendered frame ran ~4% slow at 59.9 Hz. */
		uint64_t sim_now_us = sys_time_get_system_time();
		uint64_t interval_us = sim_now_us - sim_last_us;
		uint64_t sim_elapsed_us = interval_us + sim_sub_ms_us;
		/* Measure uncapped wall time, including work after the previous tick.
		 * Wait until static is on screen before flushing anything to USB. */
		if (game.phase == G_PLAY && !game.monitor && game.monitor_ms && game.side_attack_armed) {
			if (interval_us > reveal_peak) reveal_peak = interval_us;
		} else if (game.phase == G_SCARE && !waiting_freddy) {
			attack_id = game.killer;
			if (interval_us > attack_peak) attack_peak = interval_us;
		} else if (game.phase == G_DEAD && attack_id >= 0) {
			if (interval_us > static_peak) static_peak = interval_us;
			if (game.phase_ms >= 100) {
				RELEASE_LOG("  scare killer=%d max_frame_us reveal=%llu attack=%llu static=%llu\n",
				       attack_id, (unsigned long long)reveal_peak,
				       (unsigned long long)attack_peak, (unsigned long long)static_peak);
				if (attack_id == 0 || attack_id == SCARE_POWER_OUT)
					RELEASE_LOG("  Freddy pre-play wait_ms=%u\n", freddy_wait_ms);
				freddy_wait_ms = 0;
				attack_id = -1;
				reveal_peak = attack_peak = static_peak = 0;
			}
		}
		sim_last_us = sim_now_us;
		unsigned sim_dt_ms = (unsigned)(sim_elapsed_us / 1000);
		sim_sub_ms_us = sim_elapsed_us % 1000;
		if (sim_dt_ms > 100)
			sim_dt_ms = 100;
		sim_accum_ms += sim_dt_ms;
		while (!waiting_freddy && sim_accum_ms >= SIMULATION_STEP_MS) {
			/* Keep presenting the loading card until all three sequences are
			 * resident. No gameplay or phone audio runs during this wait. */
			if (game.phase == G_INTRO && indexed_enabled && !indexed_ready &&
			    game.phase_ms + SIMULATION_STEP_MS >= NIGHT_CARD_DURATION_MS - NIGHT_CARD_FADE_OUT_MS) {
				sim_accum_ms = 0;
				break;
			}
			int was_playing = game.phase == G_PLAY || game.phase == G_OUTAGE;
			game_tick(&game, SIMULATION_STEP_MS);
			if (was_playing && game.phase == G_SCARE &&
			    (game.killer == 0 || game.killer == SCARE_POWER_OUT)) {
				waiting_freddy = 1;
				sim_accum_ms -= SIMULATION_STEP_MS;
				break;
			}
			ps3_audio_dispatch_game(&game);
			sim_accum_ms -= SIMULATION_STEP_MS;
		}
		/* Keep rendering while the decoder runs. The pending stop/scream
		 * commands stay queued until the first frame can actually be drawn. */
		if (waiting_freddy) {
			int ready = request_scare(ctx, game.killer, 0);
			game.elapsed += sim_accum_ms;
			freddy_wait_ms += sim_accum_ms;
			if (game.monitor_ms) {
				game.monitor_ms += sim_accum_ms;
				if (game.monitor_ms >= MONITOR_DURATION) game.monitor_ms = 0;
			}
			sim_accum_ms = 0;
			if (!game.monitor_ms && (ready || freddy_wait_ms >= 12000)) {
				/* A missing asset must not leave the player stuck forever. */
				waiting_freddy = 0;
				if (!ready) RELEASE_LOG("  Freddy cache timeout, using fallback\n");
				ps3_audio_dispatch_game(&game);
			}
		}
		if (foxy_perf.active && (game.phase != G_SCARE || game.killer != 3)) {
			RELEASE_LOG("  Foxy playback draws=%d skipped=%d uploads=%d fallback_loads=%d max_interval_us=%llu slot_wait_us=%llu\n",
			       foxy_perf.draws, foxy_perf.skipped, foxy_perf.uploads,
			       foxy_perf.fallback_loads, (unsigned long long)foxy_perf.max_interval_us,
			       (unsigned long long)foxy_perf.slot_wait_us);
			memset(&foxy_perf, 0, sizeof(foxy_perf));
		}
		persist_game_save(&game, last_saved, sim_now_us, 0);
		int rumble = !waiting_freddy && game.save.options.vibration &&
		             (game.phase == G_SCARE || game.phase == G_CREEPY_END);
		if (rumble != rumbling) {
			padActParam act = {0};
			act.small_motor = rumble ? 1 : 0;
			act.large_motor = rumble ? 220 : 0;
			for (int i = 0; i < MAX_PADS; ++i)
				if (padinfo.status[i])
					ioPadSetActDirect((u32)i, &act);
			rumbling = rumble;
		}
		if (game.phase == G_OUTAGE) request_scare(ctx, SCARE_POWER_OUT, 0);
		int preload_freddy = game.phase == G_PLAY && !game.side_attack_armed &&
		                     (game.position[0] == 122 ||
		                      (game.position[0] == 81 && !game.jam[0] && !game.jam[1] &&
		                       game.position[1] != 99 && game.position[2] != 100));
		if (!indexed_enabled && bonnie_bank && scare_bank && !preload_freddy &&
		    (game.phase == G_TITLE || game.phase == G_INTRO || game.phase == G_WARNING ||
		     game.phase == G_NEWSPAPER || game.phase == G_PLAY)) {
			if (!__atomic_load_n(&bonnie_ready, __ATOMIC_ACQUIRE))
				request_scare(ctx, 1, 0);
			else if (game.phase != G_PLAY || game.position[0] != 122)
				request_scare(ctx, 2, 0);
		}
		/* Decode an attacker’s frames while they are at the office threshold,
		 * before a tablet close can switch directly into the scare phase. */
		if (game.phase == G_PLAY) {
			/* Foxy's frames are read/decompressed in the background throughout
			 * the night, well before a run can turn into the jumpscare. */
			request_scare(ctx, 3, 0);
			if (game.side_attack_armed & 1)
				request_scare(ctx, 1, 0);
			else if (game.side_attack_armed & 2)
				request_scare(ctx, 2, 0);
			else if (preload_freddy)
				request_scare(ctx, 0, 0);
			else if (game.position[1] == 99 || game.position[1] == 101)
				request_scare(ctx, 1, 0);
			else if (game.position[2] == 100 || game.position[2] == 102)
				request_scare(ctx, 2, 0);
		}
		/* Until menu artwork is rendered, provide visible left/right pad
		 * feedback on the office panorama at every phase. Gameplay switches
		 * to the simulation's real office pan value. */
		if (game.phase != G_PLAY) {
			if (frame_held & IN_LEFT) preview_pan -= 8;
			if (frame_held & IN_RIGHT) preview_pan += 8;
			if (preview_pan < 0) preview_pan = 0;
			if (preview_pan > 320) preview_pan = 320;
		}
		/* The outage remains in the office scene. Keep the player's current
		 * left/center/right view when power dies instead of falling back to the
		 * title-menu preview pan. */
		int view_pan = game.phase == G_PLAY || game.phase == G_WIN || game.phase == G_SCARE ||
		                       game.phase == G_OUTAGE
		                   ? game.pan
		                   : preview_pan;
		apply_display_mode(game.save.options.display);
		office_panorama = game_panorama(&game.save.options);
		update_view_pan(view_pan);
		int outage_attack = game.phase == G_SCARE && game.killer == SCARE_POWER_OUT;
		if ((game.phase != G_OUTAGE && !outage_attack && outage_background_shown) ||
		    (game.phase != G_DEAD && gameover_background_shown) ||
		    (game.phase != G_ENDING && ending_background_shown) ||
		    (game.phase != G_CUSTOM && custom_night_art_active)) {
			cellGcmFinish(ctx, 1);
			if (office_background_backup)
				memcpy(texture_pixels, office_background_backup,
				       (size_t)texture_pitch * texture_height);
			outage_background_shown = 0;
			gameover_background_shown = 0;
			gameover_background_state = 0;
			ending_background_shown = 0;
			ending_background_width = ending_background_height = 0;
			custom_night_art_active = 0;
			custom_night_art_state = 0;
		}
		if (camera_dynamic_active &&
		    !(game.phase == G_PLAY && game.monitor && !game.monitor_ms)) {
			/* The camera path temporarily reuses the resident office surface. Put
			 * the office image back before any non-monitor scene can sample it. */
			cellGcmFinish(ctx, 1);
			memcpy(texture_pixels, office_background_backup,
			       (size_t)texture_pitch * texture_height);
			camera_dynamic_active = 0;
			camera_dynamic_handle = -1;
		}
		if (last_phase != game.phase && game.phase != G_SCARE &&
		    (game.phase != G_DEAD || game.phase_ms >= 100)) {
			RELEASE_LOG("  phase=%d night=%d hour=%d power=%d\n", game.phase,
			       game.night, game.hour, game.power);
			last_phase = game.phase;
		}
		static int last_hallucination_state;
		if (!!game.hallucination_left != last_hallucination_state) {
			RELEASE_LOG("  hallucination=%s remaining_ms=%u\n",
			       game.hallucination_left ? "active" : "inactive",
			       game.hallucination_left);
			last_hallucination_state = !!game.hallucination_left;
		}

		/* Tint the viewport bars by game phase so the portable simulation
		 * remains observable even before menu artwork is composed. */
		u32 clear = game.phase == G_WARNING ? 0xff000000u
		          : game.phase == G_OUTAGE && game.outage_stage >= 2
		                ? 0xff000000u
		          : game.phase == G_PLAY ? 0xff000000u
		          : game.phase == G_TITLE || game.phase == G_CONFIRM_NEW ||
		            game.phase == G_NEWSPAPER || game.phase == G_INTRO || game.phase == G_WIN ||
	            game.phase == G_ENDING ||
		            game.phase == G_SCARE || game.phase == G_DEAD ||
	            game_options_phase(game.phase) || game.phase == G_EXTRAS || game.phase == G_CUSTOM
	                ? 0xff000000u : 0xff202830u;
		cellGcmSetClearColor(ctx, clear);
		cellGcmSetClearSurface(ctx,
			GCM_CLEAR_R | GCM_CLEAR_G | GCM_CLEAR_B | GCM_CLEAR_A);

		if (game.phase == G_WARNING) {
			draw_warning_screen(ctx, &game);
		} else if (game.phase == G_TITLE || game.phase == G_CONFIRM_NEW) {
			draw_title_menu(ctx, &game);
		} else if (game.phase == G_NEWSPAPER) {
			draw_newspaper_screen(ctx, &game);
		} else if (game.phase == G_INTRO) {
			draw_night_loading_card(ctx, &game);
		} else if (game.phase == G_WIN) {
			if (game.phase_ms < WIN_ROLL_START_MS) {
				rsxDrawVertexArray(ctx, GCM_TYPE_TRIANGLE_STRIP, 0, quad_vertex_count[0]);
				draw_room_controls(ctx, &game, view_pan, 1);
				draw_game_hud(ctx, &game);
			}
			draw_win_screen(ctx, &game);
		} else if (game.phase == G_ENDING) {
			draw_ending_screen(ctx, &game);
		} else if (game.phase == G_OUTAGE) {
			draw_outage_screen(ctx, &game, view_pan);
			if (game.outage_stage < 2)
				draw_office_plushies(ctx, &game, view_pan, 1);
			/* Outage backgrounds are full-screen; redraw the door controls above
			 * them so the authored door-up animations remain visible. If the
			 * tablet was raised at power loss, play its normal lowering animation
			 * over the outage transition as well. */
			draw_room_controls(ctx, &game, view_pan, 0);
			if (game.monitor_ms)
				draw_monitor_transition(ctx, &game);
		} else if (outage_attack) {
			/* Keep the final dark room under the cropped opening frames. */
			draw_outage_screen(ctx, &game, view_pan);
			if (!waiting_freddy)
				draw_scare_screen(ctx, &game, game.phase_ms + sim_accum_ms);
		} else if (waiting_freddy) {
			rsxDrawVertexArray(ctx, GCM_TYPE_TRIANGLE_STRIP, 0, quad_vertex_count[0]);
			draw_office_fan(ctx, &game, view_pan);
			draw_room_controls(ctx, &game, view_pan, 1);
			draw_office_plushies(ctx, &game, view_pan, 0);
			if (game.monitor_ms) draw_monitor_transition(ctx, &game);
		} else if (game.phase == G_SCARE) {
			unsigned scare_elapsed = game.phase_ms + sim_accum_ms;
			if ((game.killer == 1 || game.killer == 2) && game.side_attack_armed)
				scare_elapsed += MONITOR_DURATION;
			if (game.killer == 3) {
				/* Foxy uses a transparent foreground sequence over one live room
				 * pass. Draw the door before Foxy so its edge cannot cover him. The
				 * control panels remain above the scare image, as in normal play. */
				rsxDrawVertexArray(ctx, GCM_TYPE_TRIANGLE_STRIP, 0, quad_vertex_count[0]);
				draw_office_fan(ctx, &game, view_pan);
				draw_room_controls(ctx, &game, view_pan, 0);
			}
			draw_scare_screen(ctx, &game, scare_elapsed);
			if (game.killer == 3)
				draw_room_control_panels(ctx, &game, view_pan);
		} else if (game.phase == G_DEAD) {
			draw_dead_screen(ctx, &game);
		} else if (game.phase == G_OPTIONS) {
			draw_options_menu(ctx,&game);
		} else if (game.phase == G_AUDIO_OPTIONS) {
			draw_audio_menu(ctx,&game);
		} else if (game.phase == G_EXTRAS) {
			draw_extras_menu(ctx,&game);
		} else if (game.phase == G_VITA_OPTIONS) {
			draw_vita_options_menu(ctx,&game);
		} else if (game.phase == G_CONTROL_OPTIONS) {
			draw_controls_menu(ctx,&game);
		} else if (game.phase == G_CUSTOM) {
			draw_custom_night(ctx, &game);
		} else if (game.phase == G_PLAY && game.monitor && !game.monitor_ms) {
			draw_camera_monitor(ctx, &game);
		} else if (game.phase == G_PLAY && game.monitor_ms && !game.monitor &&
		           game.side_attack_armed) {
			/* Android's opening scare art is a full-room composition. Start it
			 * beneath the separately animated tablet as it lowers, then continue
			 * the same animation clock after the tablet reaches the office view. */
			int killer = (game.side_attack_armed & 1) ? 1 : 2;
			Game reveal = game;
			reveal.killer = killer;
			unsigned reveal_ms = MONITOR_DURATION > game.monitor_ms
			                         ? MONITOR_DURATION - game.monitor_ms : 0;
			draw_scare_screen(ctx, &reveal, reveal_ms);
			draw_room_controls(ctx, &game, view_pan, 1);
			draw_monitor_transition(ctx, &game);
		} else {
			rsxDrawVertexArray(ctx, GCM_TYPE_TRIANGLE_STRIP, 0, quad_vertex_count[0]);
			if (game.phase == G_PLAY)
				draw_office_fan(ctx, &game, view_pan);
			draw_room_controls(ctx, &game, view_pan, 1);
			draw_office_plushies(ctx, &game, view_pan, 0);
			if (game.phase == G_PLAY && game.monitor_ms)
				draw_monitor_transition(ctx, &game);
		}
		float hallucination_x = 0.0f, hallucination_y = 0.0f;
		int hallucination_image = hallucination_flash_image(&game,
								    &hallucination_x,
								    &hallucination_y);
		if (game.phase == G_PLAY &&
		    ((game.golden == 2 && !game.monitor) || game.hallucination_left)) {
			/* Draw rare art through the existing office texture allocation. */
			apply_rare_event_visuals(ctx, &game, view_pan, hallucination_image,
						 hallucination_x, hallucination_y);
		}
		if (game.phase == G_PLAY && hallucination_image < 0)
			draw_game_hud(ctx, &game);
		if (game.phase == G_SCARE && !outage_attack)
			draw_game_hud(ctx, &game);
		draw_game_captions(ctx, &game);
		if (hallucination_image < 0)
			draw_debug_status(&game);

		flip_and_setup_next(ctx);
		frame++;
	}

	finish_scare_load();
	persist_game_save(&game, last_saved, sys_time_get_system_time(), 1);
	ps3_audio_shutdown();
	RELEASE_LOG("  frontend closed after %d frames; final phase=%d night=%d power=%d\n",
	       frame, game.phase, game.night, game.power);
	if (rumbling) {
		padActParam act = {0};
		for (int i = 0; i < MAX_PADS; ++i)
			ioPadSetActDirect((u32)i, &act);
	}
	program_exit(ctx);
	if (debug_font_ready)
		cellDbgFontExitGcm();
	ioPadEnd();
	RELEASE_LOG("fnaf1_ps3: frontend done\n");
	return 0;
}


