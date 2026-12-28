import 'dart:io';

import 'package:test/test.dart';

/// The sound path's two ends, compiled for this computer.
void main() {
  late Directory work;
  setUp(() => work = Directory.systemTemp.createTempSync('audio'));
  tearDown(() => work.deleteSync(recursive: true));

  Future<void> run(String source, List<String> with_) async {
    File('${work.path}/test.c').writeAsStringSync(source);
    final compiled = await Process.run('cc', [
      '-Wall',
      '-Werror',
      '-Inative/host',
      '-Inative/launcher',
      '${work.path}/test.c',
      ...with_,
      '-lpthread',
      '-o',
      '${work.path}/test',
    ]);
    expect(compiled.exitCode, 0, reason: '${compiled.stderr}');
    final ran = await Process.run('${work.path}/test', []);
    expect(ran.stdout, 'ok\n', reason: '${ran.stderr}');
  }

  test('the launcher keeps what it has not yet played', () async {
    await run(r'''
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "ring.h"

int main(void) {
  static ring_t ring;
  static uint8_t in[RING_BYTES], out[RING_BYTES];
  assert(ring_room(&ring) == RING_BYTES);
  // Many times round.
  for (int turn = 0; turn < 100; turn++) {
    for (int i = 0; i < 5000; i++) in[i] = turn + i;
    ring_write(&ring, in, 5000);
    assert(ring_room(&ring) == RING_BYTES - 5000);
    ring_read(&ring, out, 5000);
    assert(!memcmp(in, out, 5000));
  }
  // What it lacks is silence.
  memset(in, 7, 10), memset(out, 9, 20);
  ring_write(&ring, in, 10);
  ring_read(&ring, out, 20);
  assert(out[9] == 7 && out[10] == 0 && out[19] == 0);
  puts("ok");
  return 0;
}
''', []);
  });

  // Lunacy asks for up to eight blocks back to back, then none for a while.
  test('the launcher holds enough for a burst before it starts', () async {
    await run(
      r'''
#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>
#include "launcher.h"
#include "sdl.h"

static void (*play)(void *, uint8_t *, int);
static int paused = 1;
int SDL_OpenAudio(SDL_AudioSpec *want, SDL_AudioSpec *have) { play = want->callback; return 0; }
void SDL_PauseAudio(int on) { paused = on; }
void SDL_CloseAudio(void) {}
char *SDL_GetError(void) { return ""; }
void say(const char *format, ...) {}
int io_all(int fd, void *data, size_t length, int writing) {
  for (size_t done = 0; done < length;) {
    ssize_t n = read(fd, (char *)data + done, length - done);
    if (n <= 0) return -1;
    done += n;
  }
  return 0;
}

int main(void) {
  int ends[2];
  assert(!socketpair(AF_UNIX, SOCK_STREAM, 0, ends));
  audio_start(ends[1]);
  static uint8_t period[4096], got[4096];
  memset(period, 1, sizeof period);
  assert(paused);
  while (paused) {
    char asked;
    audio_ask();
    assert(recv(ends[0], &asked, 1, MSG_DONTWAIT) == 1);
    assert(write(ends[0], period, sizeof period) == sizeof period);
    audio_receive();
  }
  for (int i = 0; i < 8; i++) {
    play(NULL, got, sizeof got);
    assert(!memcmp(got, period, sizeof got));
  }
  puts("ok");
  return 0;
}
''',
      ['native/launcher/audio.c'],
    );
  });

  // On a TouchPad one turn of the launcher's loop can take longer than a period plays for, so
  // asking for one period a turn left the ring empty and the music stuttered.
  test('the launcher asks for every period it has room for, and takes all that came',
      () async {
    await run(
      r'''
#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>
#include "launcher.h"
#include "ring.h"
#include "sdl.h"

static void (*play)(void *, uint8_t *, int);
static int paused = 1;
int SDL_OpenAudio(SDL_AudioSpec *want, SDL_AudioSpec *have) { play = want->callback; return 0; }
void SDL_PauseAudio(int on) { paused = on; }
void SDL_CloseAudio(void) {}
char *SDL_GetError(void) { return ""; }
void say(const char *format, ...) {}
int io_all(int fd, void *data, size_t length, int writing) {
  for (size_t done = 0; done < length;) {
    ssize_t n = read(fd, (char *)data + done, length - done);
    if (n <= 0) return -1;
    done += n;
  }
  return 0;
}

int main(void) {
  int ends[2];
  assert(!socketpair(AF_UNIX, SOCK_STREAM, 0, ends));
  audio_start(ends[1]);
  static uint8_t period[4096], got[4096];
  char asked[64];
  const int all = RING_BYTES / 4096;
  // An empty ring: every period at once, and no more until one is played.
  audio_ask();
  assert(recv(ends[0], asked, sizeof asked, MSG_DONTWAIT) == all);
  audio_ask();
  assert(recv(ends[0], asked, sizeof asked, MSG_DONTWAIT) < 0);
  // All of them answered before the launcher looks: one look takes them all.
  for (int i = 0; i < all; i++) {
    memset(period, i + 1, sizeof period);
    assert(write(ends[0], period, sizeof period) == sizeof period);
  }
  audio_receive();
  assert(!paused);
  for (int i = 0; i < 2; i++) {
    play(NULL, got, sizeof got);
    assert(got[0] == i + 1 && got[sizeof got - 1] == i + 1);
  }
  // Two played: two asked for.
  audio_ask();
  assert(recv(ends[0], asked, sizeof asked, MSG_DONTWAIT) == 2);
  for (int i = 2; i < all; i++) {
    play(NULL, got, sizeof got);
    assert(got[0] == i + 1 && got[sizeof got - 1] == i + 1);
  }
  puts("ok");
  return 0;
}
''',
      ['native/launcher/audio.c'],
    );
  });

  test('the JACK stand-in sends what the app plays when asked', () async {
    await run(
      r'''
#include <assert.h>
#include <stdio.h>
#include <sys/socket.h>
#include <unistd.h>
#include "jack.h"

static int ends[2];
int audio_connect(void) { return ends[1]; }

static jack_port_t *left, *right;
static int process(jack_nframes_t frames, void *arg) {
  float *l = jack_port_get_buffer(left, frames), *r = jack_port_get_buffer(right, frames);
  for (jack_nframes_t i = 0; i < frames; i++) l[i] = 0.5f, r[i] = i ? -2.0f : 2.0f;
  return 0;
}

int main(void) {
  assert(!socketpair(AF_UNIX, SOCK_STREAM, 0, ends));
  jack_status_t status;
  jack_client_t *client = jack_client_open("app", 0, &status);
  assert(client && jack_get_sample_rate(client) == 44100 && jack_get_buffer_size(client) == 1024);
  const char **outputs = jack_get_ports(client, NULL, NULL, 1 /* inputs of the device */);
  assert(outputs && outputs[0] && outputs[1] && !outputs[2]);
  jack_free(outputs);
  assert(!jack_get_ports(client, NULL, NULL, 2 /* nothing records */));
  left = jack_port_register(client, "playback0", "", 2, 0);
  right = jack_port_register(client, "playback1", "", 2, 0);
  assert(left && right && jack_port_name(left));
  assert(!jack_set_process_callback(client, process, NULL));
  assert(!jack_activate(client));

  static short got[2048];
  for (int ask = 0; ask < 3; ask++) {
    assert(write(ends[0], "+", 1) == 1);
    for (size_t at = 0; at < sizeof got;) {
      ssize_t n = read(ends[0], (char *)got + at, sizeof got - at);
      assert(n > 0);
      at += n;
    }
    assert(got[0] == 16383 && got[1] == 32767 && got[2] == 16383 && got[3] == -32767);
  }
  assert(!jack_deactivate(client));
  assert(!jack_client_close(client));
  puts("ok");
  return 0;
}
''',
      ['native/host/jack.c'],
    );
  });
}
