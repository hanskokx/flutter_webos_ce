// Plays what the app mixes: asks it for a period for each one there is room for.
#include <poll.h>
#include <unistd.h>
#include "launcher.h"
#include "ring.h"
#include "sdl.h"

#define PERIOD_BYTES 4096  // 1024 frames of 16-bit stereo.

static ring_t ring;
static int sound = -1, asked, playing;  // asked: periods asked for and not yet come.

static void fill(void *data, uint8_t *stream, int length) { ring_read(&ring, stream, length); }

void audio_stop(void) {
  if (sound < 0) return;
  SDL_CloseAudio();
  close(sound);
  sound = -1;
}

void audio_start(int socket) {
  audio_stop();
  SDL_AudioSpec want = {.freq = 44100, .format = 0x8010 /* signed 16-bit */, .channels = 2, .samples = 1024,
                        .callback = fill};
  if (SDL_OpenAudio(&want, 0)) {
    say("launcher: sound failed to open: %s", SDL_GetError());
    close(socket);
    return;
  }
  ring.written = ring.read = 0;
  sound = socket, asked = playing = 0;  // Plays once there is enough for a burst.
  say("launcher: sound opened");
}

int audio_socket(void) { return sound; }

// Every period there is room for is asked for at once, and the app mixes them one after
// another while this loop is busy elsewhere. One at a time, each period cost a turn of the
// loop, which replays a frame of GL as well: on a TouchPad a turn took longer than the 23 ms
// a period plays for, the ring never filled, and the music stuttered (2026-12-28).
void audio_ask(void) {
  if (sound < 0) return;
  static const char more[RING_BYTES / PERIOD_BYTES] = {[0 ... RING_BYTES / PERIOD_BYTES - 1] = '+'};
  int want = (int)(ring_room(&ring) / PERIOD_BYTES) - asked;
  if (want <= 0) return;
  if (write(sound, more, want) == want) asked += want;
  else audio_stop();
}

// Takes every period that has come, not only the first.
void audio_receive(void) {
  static uint8_t period[PERIOD_BYTES];
  do {
    if (!asked || io_all(sound, period, sizeof period, 0)) {
      audio_stop();  // The app closed its end.
      return;
    }
    ring_write(&ring, period, sizeof period);
    asked--;
  } while (asked && poll(&(struct pollfd){sound, POLLIN}, 1, 0) > 0);
  if (!playing && ring_room(&ring) < PERIOD_BYTES) playing = 1, SDL_PauseAudio(0);
}
