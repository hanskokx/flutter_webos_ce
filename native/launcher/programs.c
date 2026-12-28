#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>
#include "../host/spin.h"
#include "bus.h"
#include "launcher.h"
#include "tilt.h"

static uint8_t *payload;
static size_t cap;
static int receive(int fd, uint32_t h[3]) {
  if (io_all(fd, h, 12, 0)) return -1;
  if (h[2] > cap && !(payload = realloc(payload, cap = h[2]))) return -1;
  return io_all(fd, payload, h[2], 0);
}

// Where bus replies go: the program's own socket.
static int program_socket = -1;
static void to_program(const char *message, size_t length) {
  uint32_t header[3] = {101, 0, length};
  if (program_socket < 0) return;
  io_all(program_socket, header, sizeof header, 1);
  io_all(program_socket, (void *)message, length, 1);
}

// The launcher's own call, for webOS's rotation lock: its number is not one an app would pick.
#define LOCK_CALL "-2147483647"
static int lock = -1;
static void from_bus(const char *message, size_t length) {
  const size_t id = strlen(LOCK_CALL "\n");
  if (length < id || strncmp(message, LOCK_CALL "\n", id)) {
    to_program(message, length);
    return;
  }
  char json[BUS_MESSAGE + 1];
  snprintf(json, sizeof json, "%.*s", (int)(length - id), message + id);
  int says = rotation_lock(json);
  if (says >= 0 && says != lock) say("launcher: the screen's rotation is %s", says ? "locked" : "free");
  if (says >= 0) lock = says;
}

// Copies what a child prints into the log, a line at a time.
static struct { char line[900]; int n; } printed;
static int hear(int fd) {
  char data[512];
  int got = read(fd, data, sizeof data);
  for (int i = 0; i < got; i++) {
    if (data[i] != '\n' && printed.n < (int)sizeof printed.line - 1) printed.line[printed.n++] = data[i];
    else printed.line[printed.n] = 0, printed.n = 0, say("  | %s", printed.line);
  }
  return got;
}

static void child_setup(void) {
  if (!lunacy) unsetenv("LD_PRELOAD"), unsetenv("LD_LIBRARY_PATH");
  // Lunacy hands every app a framebuffer path of its own.
  unsetenv("LUNACY_PDK_FB");
  char name[64], size[16];
  snprintf(name, sizeof name, "flutter_webos_ce.%d", getppid());
  setenv("LUNACY_PDK_SOCKET", name, 1);
  setenv("FLUTTER_WEBOS_MEDIA", media, 1);
  setenv("FLUTTER_WEBOS_APP_ID", app_id, 1);
  snprintf(size, sizeof size, "%d", dpi);
  setenv("FLUTTER_WEBOS_DPI", size, 1);
  snprintf(size, sizeof size, "%d", width);
  setenv("LUNACY_PDK_SCREEN_W", size, 1), setenv("FLUTTER_WEBOS_SCREEN_W", size, 1);
  snprintf(size, sizeof size, "%d", height);
  setenv("LUNACY_PDK_SCREEN_H", size, 1), setenv("FLUTTER_WEBOS_SCREEN_H", size, 1);
}

// A device runs our own loader. So does Lunacy where it runs ARM programs natively, through
// its loader (LUNACY_PDK_REEXEC): its preload would hand the program to that loader, which is
// soft-float and refuses these hard-float programs ("cannot open shared object file"; a
// Surface Duo, 2026-12-28), while lib/ld, which names no loader, it leaves to the kernel.
// Under Lunacy's emulator the preload reruns the program through qemu, which reads lib/ld
// from the program; there the kernel must not run lib/ld itself, or Android's seccomp
// filter kills it (SIGSYS, on a Pixel Tablet).
static void execute(const char *program) {
  char *direct[] = {(char *)program, NULL};
  char *loader[] = {"lib/ld", "--library-path", "lib", (char *)program, NULL};
  const char *rerun = getenv("LUNACY_PDK_REEXEC");
  char **run = rerun && strstr(rerun, "qemu") ? direct : loader;
  execv(run[0], run);
  printf("cannot run %s\n", program);
  _exit(127);
}

// The file both sides map for the software-drawn picture. Lunacy's children cannot use /tmp, so
// the app's own folder comes first there.
static uint8_t *framebuffer(char *path, size_t size) {
  char temporary[200], internal[200];
  snprintf(temporary, sizeof temporary, "/tmp/%s.fb", app_id);
  snprintf(internal, sizeof internal, "/media/internal/.%s.fb", app_id);
  const char *places[] = {lunacy ? "framebuffer" : temporary, lunacy ? temporary : "framebuffer", internal};
  int fd = -1;
  for (int i = 0; i < 3 && fd < 0; i++) {
    fd = open(places[i], O_RDWR | O_CREAT, 0600);
    snprintf(path, size, "%s", places[i]);
  }
  if (fd < 0 || ftruncate(fd, width * height * 4)) return NULL;
  uint8_t *map = mmap(NULL, width * height * 4, PROT_READ, MAP_SHARED, fd, 0);
  close(fd);
  return map == MAP_FAILED ? NULL : map;
}

int program_run(int server, const char *program, int software, const char *state) {
  say("launcher: starting %s", program);
  char path[200] = "";
  uint8_t *picture = NULL;
  if (software && !(picture = framebuffer(path, sizeof path))) return say("launcher: no framebuffer"), FAILED;
  int out[2];
  if (pipe(out)) return FAILED;
  pid_t child = fork();
  if (!child) {
    child_setup();
    if (picture) setenv("LUNACY_PDK_FB", path, 1);
    dup2(out[1], 1), dup2(out[1], 2), close(out[0]), close(server);
    execute(program);
  }
  close(out[1]);
  bus_begin();
  const char *ask = LOCK_CALL "\n1\npalm://com.palm.systemservice/getPreferences\n{\"keys\":[\"rotationLock\"],\"subscribe\":true}";
  lock = -1;
  bus_request(ask, strlen(ask), from_bus);
  int video = -1, gl = -1, pipe_fd = out[0], status = 0, result = FAILED;
  int before = replay_frames(), frames = 0;
  double since = now(), first_frame = 0;
  // How the device is held, as last told to the program, and the turn it draws with.
  int held = -1, turn = 0, turned_from = 0, turning = 0;
  double turn_began = 0;  // When the first picture of the new shape came.
  for (;;) {
    audio_ask();
    struct pollfd fds[5 + BUS_FDS] = {{server, POLLIN}, {video, POLLIN}, {gl, POLLIN}, {pipe_fd, POLLIN}, {audio_socket(), POLLIN}};
    poll(fds, 5 + bus_fds(fds + 5), 4);
    program_socket = video;
    bus_receive(from_bus);
    uint32_t h[3];
    if (fds[4].revents) audio_receive();
    if (fds[0].revents) {
      int fd = accept(server, NULL, NULL);
      char hello = 0;
      io_all(fd, &hello, 1, 0);
      if (hello == 'V') video = fd;
      else if (hello == 'G') gl = fd;
      else if (hello == 'A') audio_start(fd);
      else close(fd);
    }
    // Locked, the program keeps the turn it has. The answer comes at once where there is one.
    int now_held = video >= 0 && lock != 1 && (!lock || now() - since > 1) ? tilt_read(width > height) : -1;
    if (now_held >= 0 && now_held != held) {
      uint32_t message[3] = {24 /* held */, held = now_held, 0};
      io_all(video, message, sizeof message, 1);
    }
    if (fds[1].revents) {
      if (receive(video, h)) close(video), video = -1;
      else if (h[0] == 100 /* keyboard */) keyboard(h[1]);
      else if (h[0] == 101 /* bus */) program_socket = video, bus_request((const char *)payload, h[2], to_program);
      else if (h[0] == 102 /* turn */) {
        turned_from = turn, turn = h[1] & 3;
        turning = first_frame != 0, turn_began = 0;
      } else if (h[0] == 2 /* LPDK_FRAME */ && picture) {
        if (turning && !turn_began) turn_began = now();
        double t = turning ? (now() - turn_began) / SPIN_SECONDS : 1;
        screen_show_picture(picture, turn, spin_degrees(turned_from, turn, t)), frames++;
      }
    }
    // The software program's picture is turned here, so its turn is animated here.
    if (picture && turning && turn_began) {
      double t = (now() - turn_began) / SPIN_SECONDS;
      screen_show_picture(picture, turn, spin_degrees(turned_from, turn, t));
      if (t >= 1) turning = 0;
    }
    if (fds[2].revents) {
      if (receive(gl, h)) close(gl), gl = -1;
      else if (h[0] == 6 /* LPDK_GL */) {
        size_t n;
        const uint8_t *answers = replay_batch(payload, h[2], &n);
        if (n) io_all(gl, (void *)answers, n, 1);
        frames = replay_frames() - before;
      }
    }
    if (fds[3].revents && hear(pipe_fd) <= 0) pipe_fd = -1;
    if (frames && !first_frame) first_frame = now(), say("launcher: first frame after %.1f s", first_frame - since);
    // An app that has been up this long did not take the launcher down with it.
    if (state && first_frame && now() - first_frame > 5) unlink(state), state = NULL;
    if (input_poll(video)) {
      say("launcher: card closed");
      kill(child, SIGKILL), waitpid(child, &status, 0);
      result = CLOSED;
      break;
    }
    if (waitpid(child, &status, WNOHANG) == child) {
      while (pipe_fd >= 0 && hear(pipe_fd) > 0) {}
      say("launcher: %s ended with status 0x%x", program, status);
      if (!status && frames) result = QUIT;
      break;
    }
    // Only the first frame is waited for: an idle app draws nothing.
    if (!frames && now() - since > 30) {
      say("launcher: %s drew nothing", program);
      kill(child, SIGKILL), waitpid(child, &status, 0);
      break;
    }
  }
  close(out[0]);
  audio_stop();
  bus_stop();
  program_socket = -1;
  if (video >= 0) close(video);
  if (gl >= 0) close(gl);
  if (picture) munmap(picture, width * height * 4);
  return result;
}
