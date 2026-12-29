#ifndef FNAF_GAME_EVENTS_H
#define FNAF_GAME_EVENTS_H
#include "game.h"
enum {
	/* Android scene 06-Main Room: hallucination.Active increments its local
	 * lifetime counter until event group 578 clears it at 100 frames. */
	HALLUCINATION_LIFETIME_FRAMES = 100,
	HALLUCINATION_EVENT_FPS = 60,
	HALLUCINATION_REFERENCE_FPS = 30,
	HALLUCINATION_FLASH_COUNT = 5,
	HALLUCINATION_DURATION_MS =
		(HALLUCINATION_LIFETIME_FRAMES * 1000 + HALLUCINATION_EVENT_FPS - 1) /
		HALLUCINATION_EVENT_FPS,
    /* Clickteam Android speaker channels, retained as distinct voices. */
    AUDIO_VOICES = 256,
    A_BASE_ROOM = 2,
    A_DOOR_LIGHT = 3,
    A_DOOR = 4,
    A_CAMERA = 5,
    A_MONITOR_STATIC = 6,
    A_MONITOR = 7,
    A_FOOTSTEPS = 8,
    A_SCARE = 9,
    A_KITCHEN = 10,
    A_FOXY_HIT = 11,
    A_JAM = 12,
    A_PIRATE = 13,
    A_INTRUDER = 14,
    A_AMBIENCE = 15,
    A_RUN = 16,
    A_SIGHTING = 17,
    A_DANGER = 18,
    A_PHONE = 19,
    A_DRONE = 20,
    A_HALLUCINATION = 21,
    A_FREDDY_HALL = 22,
    A_FREDDY_MOVE = 24,
    A_FREDDY_INSIDE = 25,
    A_GOLDEN = 27,
    A_CREEPY = 29,
    A_FREDDY_POWER_MUSIC = 30
};
unsigned game_event_random(Game *g, unsigned n);
void game_events_start(Game *g);
void game_events_tick(Game *g, unsigned ms);
void game_events_levels(Game *g);
void game_hallucinate(Game *g);
void game_set_date(Game *g, int month, int day);
void game_sound_volume(Game *g, int channel, int volume);
#endif
