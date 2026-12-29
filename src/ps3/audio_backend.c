#include "audio_backend.h"

#include <cell/audio.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/event.h>
#include <sys/thread.h>
#include <sys/sys_time.h>
#include <unistd.h>
#include <zlib.h>

enum {
	AUDIO_RATE = 48000,
	AUDIO_FRAMES = CELL_AUDIO_BLOCK_SAMPLES,
	AUDIO_VOICES = 256,
	AUDIO_QUEUE_SIZE = 512,
	AUDIO_QUEUE_MASK = AUDIO_QUEUE_SIZE - 1,
	/* Keep the 2,048-frame cache that sounded less choppy on hardware. The
	 * separate stdio buffer batches its small refills into fewer storage reads. */
	AUDIO_CACHE_FRAMES = 2048,
	AUDIO_FILE_BUFFER_BYTES = 131072,
	AUDIO_PRELOAD_BUDGET_BYTES = 72 * 1024 * 1024,
	AUDIO_THREAD_STACK = 0x10000,
	/* PPU priorities run from 0 (highest) to 3071 (lowest). Keep the mixer
	 * above ordinary game work so a brief main-thread spike cannot starve audio. */
	AUDIO_THREAD_PRIORITY = 1000
};

typedef struct {
	FILE *file;
	int mono;
	unsigned char *file_buffer;
	unsigned char *memory_data;
	size_t memory_bytes;
	uint32_t cache_frames;
	unsigned char cache[AUDIO_CACHE_FRAMES * 4];
} AudioPreparedSample;

typedef struct {
	int id, channel, loop, volume;
	AudioPreparedSample *prepared;
} AudioCommand;

typedef struct {
	FILE *file;
	int mono;
	int id, loop, volume, borrowed;
	uint32_t cache_frames, cache_cursor;
	unsigned char *file_buffer;
	unsigned char *memory_data;
	size_t memory_bytes, memory_cursor;
	unsigned char cache[AUDIO_CACHE_FRAMES * 4];
} AudioVoice;

static AudioCommand command_queue[AUDIO_QUEUE_SIZE];
static volatile uint32_t command_read, command_write;
static AudioVoice voices[AUDIO_VOICES];
static AudioPreparedSample *resident_effect[60];
static sys_ppu_thread_t audio_thread;
static sys_event_queue_t audio_queue;
static sys_ipc_key_t audio_key;
static CellAudioPortConfig audio_config;
static uint32_t audio_port;
static int audio_initialized, audio_thread_started;
static int audio_port_open, audio_notify_queue_created, audio_notify_registered;
static int audio_port_started;
static volatile int audio_stopping;
static volatile int audio_master_volume = 80;
static volatile int audio_music_enabled = 1;
static volatile uint64_t missing_samples;
static char audio_data_root[96] = "/app_home/fnaf1";
static float audio_limiter_gain = 1.0f;
static volatile uint64_t audio_blocks, audio_peak_events, audio_clipped_samples;
static volatile uint32_t audio_max_active_voices;
static volatile uint64_t audio_sample_opens;
static volatile uint64_t audio_timeouts, audio_wait_errors, audio_slow_blocks;
static volatile uint64_t audio_refill_calls, audio_refill_time_us, audio_max_refill_us;
static volatile uint64_t audio_refill_over_1ms, audio_refill_over_5ms;
static volatile uint64_t audio_mix_work_time_us, audio_max_mix_work_us;
static volatile uint64_t audio_command_drain_time_us, audio_max_command_drain_us;
static volatile uint64_t audio_prepare_time_us, audio_max_prepare_us, audio_prepare_count;
static volatile uint64_t audio_preloaded_bytes, audio_peak_preloaded_bytes;
static uint64_t current_block_refill_us;
void ps3_audio_set_data_root(const char *root) {
	if (root && root[0])
		snprintf(audio_data_root, sizeof(audio_data_root), "%s", root);
}

static int clamp_int(int value, int lo, int hi) {
	return value < lo ? lo : value > hi ? hi : value;
}

static void voice_close(AudioVoice *voice) {
	if (voice->file)
		fclose(voice->file);
	free(voice->file_buffer);
	if (voice->memory_data && !voice->borrowed) {
		__sync_fetch_and_sub(&audio_preloaded_bytes, voice->memory_bytes);
		free(voice->memory_data);
	}
	memset(voice, 0, sizeof(*voice));
	voice->id = -1;
}

static void prepared_sample_free(AudioPreparedSample *sample) {
	if (!sample) return;
	if (sample->file) fclose(sample->file);
	free(sample->file_buffer);
	if (sample->memory_data) {
		__sync_fetch_and_sub(&audio_preloaded_bytes, sample->memory_bytes);
		free(sample->memory_data);
	}
	free(sample);
}

/* Shared by the main-thread first read and subsequent streaming refills. */
static uint32_t read_pcm_cache(FILE *file, unsigned char *cache, int loop, int mono) {
	size_t filled = 0;
	const size_t bytes = AUDIO_CACHE_FRAMES * (mono ? 2 : 4);
	while (filled < bytes) {
		size_t got = fread(cache + filled, 1, bytes - filled, file);
		filled += got;
		if (filled == bytes) break;
		if (got == 0) {
			if (loop && feof(file)) {
				clearerr(file);
				if (fseek(file, 0, SEEK_SET) == 0) {
					size_t again = fread(cache + filled, 1, bytes - filled, file);
					filled += again;
					if (again) continue;
				}
			}
			break;
		}
	}
	return (uint32_t)(filled / (mono ? 2 : 4));
}

static AudioPreparedSample *prepare_sample(int id, int loop) {
	uint64_t start_us = sys_time_get_system_time();
	AudioPreparedSample *sample = (AudioPreparedSample *)calloc(1, sizeof(*sample));
	if (sample) {
		char path[128];
		snprintf(path, sizeof(path), "%s/audio/s%04d.pcm", audio_data_root, id);
		sample->file = fopen(path, "rb");
		if (!sample->file) {
			snprintf(path, sizeof(path), "%s/audio/s%04d.mono", audio_data_root, id);
			sample->file = fopen(path, "rb");
			sample->mono = sample->file != NULL;
		}
		if (!sample->file) {
			snprintf(path, sizeof(path), "%s/audio/s%04d.pcz", audio_data_root, id);
			sample->file = fopen(path, "rb");
			if (sample->file) {
				unsigned char header[8];
				uint32_t decoded = 0;
				if (fread(header, 1, sizeof(header), sample->file) == sizeof(header) &&
				    memcmp(header, "PCZ0", 4) == 0) {
					decoded = (uint32_t)header[4] | ((uint32_t)header[5] << 8) |
						  ((uint32_t)header[6] << 16) | ((uint32_t)header[7] << 24);
				}
				long end = fseek(sample->file, 0, SEEK_END) == 0 ? ftell(sample->file) : -1;
				if (!decoded || decoded % 4 || end <= 8 || fseek(sample->file, 8, SEEK_SET) != 0) {
					prepared_sample_free(sample); sample = NULL;
				} else {
					size_t packed_size = (size_t)end - 8;
					unsigned char *packed = malloc(packed_size);
					sample->memory_data = malloc(decoded);
					if (!packed || !sample->memory_data || fread(packed, 1, packed_size, sample->file) != packed_size) {
						free(packed); prepared_sample_free(sample); sample = NULL;
					} else {
						uLongf out_size = decoded;
						int ok = uncompress(sample->memory_data, &out_size, packed, (uLong)packed_size) == Z_OK && out_size == decoded;
						free(packed); fclose(sample->file); sample->file = NULL;
						if (!ok) { prepared_sample_free(sample); sample = NULL; }
						else {
							sample->memory_bytes = decoded;
							uint64_t now = __sync_add_and_fetch(&audio_preloaded_bytes, decoded);
							if (now > audio_peak_preloaded_bytes) audio_peak_preloaded_bytes = now;
							sample->cache_frames = (uint32_t)(decoded < sizeof(sample->cache) ? decoded : sizeof(sample->cache)) / 4;
							memcpy(sample->cache, sample->memory_data, sample->cache_frames * 4);
						}
					}
				}
			}
		}
		if (sample && sample->file) {
			/* Preload long-running beds and the Phone Guy call currently selected.
			 * Short effects stay on the buffered path to keep memory bounded. */
			int preload = (id >= 41 && id <= 45) || id == 0 || id == 1 ||
			              id == 2 || id == 37 || id == 40 || id == 7 || id == 15 || id == 20;
			if (preload && fseek(sample->file, 0, SEEK_END) == 0) {
				long length = ftell(sample->file);
				if (length > 0 && fseek(sample->file, 0, SEEK_SET) == 0) {
					uint64_t resident = __sync_fetch_and_add(&audio_preloaded_bytes,
					                                        (uint64_t)length);
					if (resident + (uint64_t)length > AUDIO_PRELOAD_BUDGET_BYTES) {
						__sync_fetch_and_sub(&audio_preloaded_bytes, (uint64_t)length);
					} else {
						sample->memory_bytes = (size_t)length;
						sample->memory_data = (unsigned char *)malloc((size_t)length);
					}
					if (sample->memory_data &&
					    fread(sample->memory_data, 1, (size_t)length, sample->file) == (size_t)length) {
						uint64_t now = audio_preloaded_bytes;
						if (now > audio_peak_preloaded_bytes)
							audio_peak_preloaded_bytes = now;
						memcpy(sample->cache, sample->memory_data,
						       sample->memory_bytes < sizeof(sample->cache) ? sample->memory_bytes : sizeof(sample->cache));
						sample->cache_frames = (uint32_t)((sample->memory_bytes < sizeof(sample->cache) ?
						                         sample->memory_bytes : sizeof(sample->cache)) / (sample->mono ? 2 : 4));
						fclose(sample->file);
						sample->file = NULL;
					} else {
						free(sample->memory_data);
						sample->memory_data = NULL;
						if (sample->memory_bytes) {
							__sync_fetch_and_sub(&audio_preloaded_bytes, sample->memory_bytes);
							sample->memory_bytes = 0;
						}
						(void)fseek(sample->file, 0, SEEK_SET);
					}
				}
			}
			if (!sample->memory_data) {
				sample->file_buffer = (unsigned char *)malloc(AUDIO_FILE_BUFFER_BYTES);
				if (sample->file_buffer &&
				    setvbuf(sample->file, (char *)sample->file_buffer, _IOFBF,
				            AUDIO_FILE_BUFFER_BYTES) != 0) {
					free(sample->file_buffer);
					sample->file_buffer = NULL;
				}
				sample->cache_frames = read_pcm_cache(sample->file, sample->cache, loop, sample->mono);
			}
			if (!sample->cache_frames) {
				prepared_sample_free(sample);
				sample = NULL;
			}
		} else if (!sample || (!sample->file && !sample->memory_data)) {
			prepared_sample_free(sample);
			sample = NULL;
		}
	}
	uint64_t elapsed = sys_time_get_system_time() - start_us;
	__sync_fetch_and_add(&audio_prepare_time_us, elapsed);
	__sync_fetch_and_add(&audio_prepare_count, 1);
	if (elapsed > audio_max_prepare_us) audio_max_prepare_us = elapsed;
	return sample;
}

static int is_music_track(int id) {
	/* These Android samples are the title, Freddy, and power-out music beds.
	 * Room loops, voice, effects, and phone calls remain unaffected by the
	 * frontend's optional music mute. */
	return id == 28 || id == 30 || id == 34 || id == 35;
}

static void voice_command(const AudioCommand *command) {
	if (command->channel < 0 || command->channel >= AUDIO_VOICES)
		return;
	AudioVoice *voice = &voices[command->channel];
	if (command->id == -1) {
		voice_close(voice);
		return;
	}
	if (command->id == -2) {
		voice->volume = clamp_int(command->volume, 0, 100);
		return;
	}
	if (command->id < 0 || command->id > 59)
		return;

	voice_close(voice);
	AudioPreparedSample *sample = command->prepared;
	if (!sample || (!sample->file && !sample->memory_data) || !sample->cache_frames) {
		prepared_sample_free(sample);
		missing_samples |= (uint64_t)1 << command->id;
		voice->id = -1;
		return;
	}
	voice->file = sample->file;
	voice->mono = sample->mono;
	voice->file_buffer = sample->file_buffer;
	voice->memory_data = sample->memory_data;
	voice->memory_bytes = sample->memory_bytes;
	voice->memory_cursor = (size_t)sample->cache_frames * (voice->mono ? 2 : 4);
	voice->cache_frames = sample->cache_frames;
	voice->cache_cursor = 0;
	memcpy(voice->cache, sample->cache, sizeof(voice->cache));
	/* Each voice owns its cursor and refill cache. Resident PCM is immutable. */
	voice->borrowed = sample == resident_effect[command->id];
	if (!voice->borrowed)
		free(sample); /* buffers and file ownership moved into voice */
	voice->id = command->id;
	voice->loop = command->loop != 0;
	voice->volume = clamp_int(command->volume, 0, 100);
	__sync_fetch_and_add(&audio_sample_opens, 1);
}

static void drain_commands(void) {
	uint32_t read = command_read;
	uint32_t write = command_write;
	__sync_synchronize();
	while (read != write) {
		voice_command(&command_queue[read & AUDIO_QUEUE_MASK]);
		++read;
	}
	__sync_synchronize();
	command_read = read;
}

/* Fill the per-voice cache. Files are raw 48 kHz stereo signed-16 PCM in
 * little-endian byte order. Decode explicitly because the PS3 PPU is big-endian. */
static int voice_refill(AudioVoice *voice) {
	uint64_t start_us = sys_time_get_system_time();
	voice->cache_frames = 0;
	voice->cache_cursor = 0;
	if (!voice->file && !voice->memory_data) {
		uint64_t elapsed = sys_time_get_system_time() - start_us;
		current_block_refill_us += elapsed;
		__sync_fetch_and_add(&audio_refill_calls, 1);
		__sync_fetch_and_add(&audio_refill_time_us, elapsed);
		return 0;
	}
	if (voice->memory_data) {
		const size_t cache_bytes = sizeof(voice->cache) / (voice->mono ? 2 : 1);
		size_t filled = 0;
		while (filled < cache_bytes && voice->memory_cursor < voice->memory_bytes) {
			size_t available = voice->memory_bytes - voice->memory_cursor;
			size_t amount = cache_bytes - filled;
			if (amount > available) amount = available;
			memcpy(voice->cache + filled, voice->memory_data + voice->memory_cursor, amount);
			filled += amount;
			voice->memory_cursor += amount;
			if (filled < cache_bytes && voice->loop && voice->memory_cursor == voice->memory_bytes)
				voice->memory_cursor = 0;
		}
		voice->cache_frames = (uint32_t)(filled / (voice->mono ? 2 : 4));
	} else {
		voice->cache_frames = read_pcm_cache(voice->file, voice->cache, voice->loop, voice->mono);
	}
	uint64_t elapsed = sys_time_get_system_time() - start_us;
	current_block_refill_us += elapsed;
	__sync_fetch_and_add(&audio_refill_calls, 1);
	__sync_fetch_and_add(&audio_refill_time_us, elapsed);
	if (elapsed > audio_max_refill_us) audio_max_refill_us = elapsed;
	if (elapsed > 1000) __sync_fetch_and_add(&audio_refill_over_1ms, 1);
	if (elapsed > 5000) __sync_fetch_and_add(&audio_refill_over_5ms, 1);
	if (!voice->cache_frames) {
		voice_close(voice);
		return 0;
	}
	return 1;
}

static int16_t pcm_s16le(const unsigned char *p) {
	uint16_t bits = (uint16_t)p[0] | ((uint16_t)p[1] << 8);
	return (int16_t)bits;
}

static void mix_block(float *out) {
	memset(out, 0, AUDIO_FRAMES * 2 * sizeof(float));
	uint32_t active_voices = 0;
	int master = audio_master_volume;
	int music = audio_music_enabled;
	__sync_synchronize();
	if (master < 0) master = 0;
	if (master > 100) master = 100;
	float master_gain = (float)master / 100.0f;
	for (int channel = 0; channel < AUDIO_VOICES; ++channel) {
		AudioVoice *voice = &voices[channel];
		if ((!voice->file && !voice->memory_data) || voice->volume <= 0 ||
		    (!music && is_music_track(voice->id)))
			continue;
		++active_voices;
		float gain = master_gain * ((float)voice->volume / 100.0f);
		for (uint32_t frame = 0; frame < AUDIO_FRAMES; ++frame) {
			if (voice->cache_cursor >= voice->cache_frames && !voice_refill(voice))
				break;
			const unsigned char *sample = voice->cache + voice->cache_cursor * (voice->mono ? 2 : 4);
			out[frame * 2] += ((float)pcm_s16le(sample) / 32768.0f) * gain;
			out[frame * 2 + 1] += ((float)pcm_s16le(sample + (voice->mono ? 0 : 2)) / 32768.0f) * gain;
			++voice->cache_cursor;
		}
	}
	/* Several ambience/effect voices can sum above full scale. Adjust the
	 * whole block's gain instead of bending individual waveforms, which made
	 * transients sound crunchy even with the soft clipper. Attack immediately
	 * before a peak, then release gradually to avoid pumping between blocks. */
	float peak = 0.0f;
	for (uint32_t i = 0; i < AUDIO_FRAMES * 2; ++i) {
		float magnitude = out[i] < 0.0f ? -out[i] : out[i];
		if (magnitude > peak) peak = magnitude;
	}
	float target_gain = peak > 0.90f ? 0.90f / peak : 1.0f;
	if (peak > 0.90f) __sync_fetch_and_add(&audio_peak_events, 1);
	if (peak > 1.0f) __sync_fetch_and_add(&audio_clipped_samples, 1);
	if (active_voices > audio_max_active_voices) audio_max_active_voices = active_voices;
	if (target_gain < audio_limiter_gain)
		audio_limiter_gain = target_gain;
	else
		audio_limiter_gain += (target_gain - audio_limiter_gain) * 0.05f;
	for (uint32_t i = 0; i < AUDIO_FRAMES * 2; ++i)
		out[i] *= audio_limiter_gain;
	__sync_fetch_and_add(&audio_blocks, 1);
}

static void audio_worker(void *unused) {
	(void)unused;
	volatile uint64_t *read_index =
		(volatile uint64_t *)(uintptr_t)audio_config.readIndexAddr;
	float *ring = (float *)(uintptr_t)audio_config.portAddr;
	uint32_t blocks = (uint32_t)audio_config.nBlock;
	uint32_t block_floats = (uint32_t)audio_config.nChannel * AUDIO_FRAMES;
	uint32_t lookahead = blocks / 2;
	float block[AUDIO_FRAMES * 2];

	while (!audio_stopping) {
		sys_event_t event;
		int rc = sys_event_queue_receive(audio_queue, &event, 10000);
		if (rc == ETIMEDOUT) {
			__sync_fetch_and_add(&audio_timeouts, 1);
			continue;
		}
		if (rc != 0) {
			__sync_fetch_and_add(&audio_wait_errors, 1);
			sysThreadYield();
			continue;
		}
		uint64_t open_start = sys_time_get_system_time();
		drain_commands();
		uint64_t open_elapsed = sys_time_get_system_time() - open_start;
		__sync_fetch_and_add(&audio_command_drain_time_us, open_elapsed);
		if (open_elapsed > audio_max_command_drain_us)
			audio_max_command_drain_us = open_elapsed;
		current_block_refill_us = 0;
		uint64_t mix_start = sys_time_get_system_time();
		mix_block(block);
		uint64_t mix_elapsed = sys_time_get_system_time() - mix_start;
		uint64_t mix_work_elapsed = mix_elapsed > current_block_refill_us ?
		                            mix_elapsed - current_block_refill_us : 0;
		__sync_fetch_and_add(&audio_mix_work_time_us, mix_work_elapsed);
		if (mix_work_elapsed > audio_max_mix_work_us)
			audio_max_mix_work_us = mix_work_elapsed;
		if (mix_elapsed > 5000)
			__sync_fetch_and_add(&audio_slow_blocks, 1);
		uint64_t index = *read_index;
		uint32_t write = (uint32_t)((index + lookahead) % blocks);
		memcpy(&ring[write * block_floats], block, sizeof(block));
	}

	/* Replace pending audio with silence before the port is stopped. */
	memset(block, 0, sizeof(block));
	for (uint32_t i = 0; i < blocks + 2; ++i) {
		sys_event_t event;
		(void)sys_event_queue_receive(audio_queue, &event, 100 * 1000);
		uint64_t index = *read_index;
		uint32_t write = (uint32_t)((index + lookahead) % blocks);
		memcpy(&ring[write * block_floats], block, sizeof(block));
	}
	for (int i = 0; i < AUDIO_VOICES; ++i)
		voice_close(&voices[i]);
	sysThreadExit(0);
}

int ps3_audio_init(void) {
	memset(command_queue, 0, sizeof(command_queue));
	memset(voices, 0, sizeof(voices));
	for (int i = 0; i < AUDIO_VOICES; ++i)
		voices[i].id = -1;
	command_read = command_write = 0;
	audio_stopping = 0;
	audio_limiter_gain = 1.0f;
	missing_samples = 0;
	audio_blocks = audio_peak_events = audio_clipped_samples = audio_sample_opens = 0;
	audio_max_active_voices = 0;
	audio_timeouts = audio_wait_errors = audio_slow_blocks = 0;
	audio_refill_calls = audio_refill_time_us = audio_max_refill_us = 0;
	audio_refill_over_1ms = audio_refill_over_5ms = 0;
	audio_mix_work_time_us = audio_max_mix_work_us = 0;
	audio_command_drain_time_us = audio_max_command_drain_us = 0;
	audio_prepare_time_us = audio_max_prepare_us = audio_prepare_count = 0;
	audio_preloaded_bytes = audio_peak_preloaded_bytes = 0;
	current_block_refill_us = 0;
	int rc = cellAudioInit();
	if (rc != 0) {
		return 0;
	}
	audio_initialized = 1;
	CellAudioPortParam param = {
		.nChannel = CELL_AUDIO_PORT_2CH,
		.nBlock = CELL_AUDIO_BLOCK_16,
		.attr = CELL_AUDIO_PORTATTR_INITLEVEL,
		.level = 1.0f
	};
	rc = cellAudioPortOpen(&param, &audio_port);
	if (rc != 0) goto fail;
	audio_port_open = 1;
	rc = cellAudioGetPortConfig(audio_port, &audio_config);
	if (rc != 0) goto fail;
	rc = cellAudioCreateNotifyEventQueue(&audio_queue, &audio_key);
	if (rc != 0) goto fail;
	audio_notify_queue_created = 1;
	rc = cellAudioSetNotifyEventQueue(audio_key);
	if (rc != 0) goto fail;
	audio_notify_registered = 1;
	(void)sysEventQueueDrain(audio_queue);
	memset((void *)(uintptr_t)audio_config.portAddr, 0, audio_config.portSize);
	rc = cellAudioPortStart(audio_port);
	if (rc != 0) goto fail;
	audio_port_started = 1;
	char name[] = "fnaf1-audio";
	rc = sysThreadCreate(&audio_thread, audio_worker, NULL,
	                     AUDIO_THREAD_PRIORITY, AUDIO_THREAD_STACK,
	                     THREAD_JOINABLE, name);
	if (rc != 0) {
		(void)cellAudioPortStop(audio_port);
		audio_port_started = 0;
		goto fail;
	}
	audio_thread_started = 1;
	/* Avoid disk reads and zlib work during tablet down, scream and death static. */
	const int effects[] = {7, 15, 20};
	for (unsigned i = 0; i < sizeof(effects) / sizeof(effects[0]); ++i) {
		int id = effects[i];
		AudioPreparedSample *s = prepare_sample(id, 0);
		if (s && !s->file && s->memory_data && s->cache_frames)
			resident_effect[id] = s;
		else
			prepared_sample_free(s);
	}
	return 1;

fail:
	if (audio_notify_registered)
		(void)cellAudioRemoveNotifyEventQueue(audio_key);
	if (audio_notify_queue_created)
		(void)sysEventQueueDestroy(audio_queue, 0);
	if (audio_port_open)
		(void)cellAudioPortClose(audio_port);
	(void)cellAudioQuit();
	audio_initialized = 0;
	audio_port_open = audio_notify_queue_created = audio_notify_registered = 0;
	audio_port_started = 0;
	audio_queue = 0;
	audio_key = 0;
	return 0;
}

static void enqueue_command(const GameSound *sound) {
	if (!audio_thread_started || !sound)
		return;
	uint32_t write = command_write;
	uint32_t read = command_read;
	if ((uint32_t)(write - read) >= AUDIO_QUEUE_SIZE)
		return; /* Drop the newest event rather than block the simulation thread. */
	AudioPreparedSample *prepared = NULL;
	if (sound->id >= 0 && sound->id <= 59) {
		prepared = resident_effect[sound->id];
		if (!prepared) prepared = prepare_sample(sound->id, sound->loop);
		if (!prepared) missing_samples |= (uint64_t)1 << sound->id;
	}
	command_queue[write & AUDIO_QUEUE_MASK] =
	    (AudioCommand){sound->id, sound->channel, sound->loop, sound->volume, prepared};
	__sync_synchronize();
	command_write = write + 1;
}

void ps3_audio_dispatch_game(Game *game) {
	if (!game)
		return;
	for (int i = 0; i < game->sound_count; ++i)
		enqueue_command(&game->sounds[i]);
	game->sound_count = 0;
	audio_music_enabled = !!game->save.options.music;
	audio_master_volume = clamp_int(game->save.options.volume, 0, 100);
	__sync_synchronize();
}

void ps3_audio_shutdown(void) {
	if (!audio_initialized)
		return;
	if (audio_thread_started) {
		audio_stopping = 1;
		__sync_synchronize();
		uint64_t result = 0;
		(void)sysThreadJoin(audio_thread, &result);
		audio_thread_started = 0;
	}
	for (int id = 0; id < 60; ++id) {
		prepared_sample_free(resident_effect[id]);
		resident_effect[id] = NULL;
	}
	if (audio_port_started)
		(void)cellAudioPortStop(audio_port);
	if (audio_notify_registered)
		(void)cellAudioRemoveNotifyEventQueue(audio_key);
	if (audio_notify_queue_created)
		(void)sysEventQueueDestroy(audio_queue, 0);
	if (audio_port_open)
		(void)cellAudioPortClose(audio_port);
	(void)cellAudioQuit();
	audio_initialized = 0;
	audio_port_open = audio_notify_queue_created = audio_notify_registered = 0;
	audio_port_started = 0;

}
