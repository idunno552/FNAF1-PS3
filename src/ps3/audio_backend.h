#ifndef FNAF_PS3_AUDIO_BACKEND_H
#define FNAF_PS3_AUDIO_BACKEND_H

#include "game.h"

/* Streaming Android APK samples through a two-channel cellAudio port. */
void ps3_audio_set_data_root(const char *root);
int ps3_audio_init(void);
void ps3_audio_dispatch_game(Game *game);
void ps3_audio_shutdown(void);

#endif
