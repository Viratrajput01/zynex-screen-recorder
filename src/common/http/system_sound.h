/* Reads the PS4's mixed system output (stereo float, 48 kHz) from the shared
 * ring that the audio service exposes. Layout as used by GPL/MIT Bluetooth
 * audio homebrew (XB-01/ps4-bt-audio, alexutzusoft/btaudio4): u32 size at 0,
 * u32 write offset at 12, samples from offset 16. Read-only. */
#ifndef ZYNEX_SYSTEM_SOUND_H
#define ZYNEX_SYSTEM_SOUND_H
#include <fcntl.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#define RING_SIZE 0x10000u
static int system_sound_on;
int zynex_system_sound_active(void) { return __atomic_load_n(&system_sound_on, __ATOMIC_RELAXED); }

static void *system_sound_loop(void *arg) {
  (void)arg;
  const volatile unsigned char *ring = NULL;
  unsigned rd = 0, heard_ago = 100000, retry = 0;
  float pcm[1024];
  for (;;) {
    usleep(5000);
    if (!pbs_recording_active()) {
      __atomic_store_n(&system_sound_on, 0, __ATOMIC_RELAXED);
      if (ring) { munmap((void *)ring, RING_SIZE); ring = NULL; }
      heard_ago = 100000; retry = 0;
      continue;
    }
    if (!ring) {
      if (retry) { retry--; continue; }
      retry = 200;
      int fd = shm_open("/shm_acap.full", O_RDONLY, 0);
      if (fd < 0) continue;
      void *p = mmap(NULL, RING_SIZE, PROT_READ, MAP_SHARED, fd, 0);
      close(fd);
      if (p == MAP_FAILED) continue;
      ring = p;
      if (*(const volatile unsigned *)ring != RING_SIZE) { munmap(p, RING_SIZE); ring = NULL; continue; }
      rd = *(const volatile unsigned *)(ring + 12);
    }
    unsigned wr = *(const volatile unsigned *)(ring + 12), n = 0;
    if (wr < 16 || wr >= RING_SIZE || (wr & 7)) continue;
    if (rd < 16 || rd >= RING_SIZE || (rd & 7)) rd = wr;
    if (heard_ago < 100000) heard_ago++;
    while (rd != wr) {
      float v = *(const volatile float *)(ring + rd);
      if (v != v) v = 0;
      if (v > 0.0001f || v < -0.0001f) heard_ago = 0;
      pcm[n++] = v;
      rd += 4;
      if (rd >= RING_SIZE) rd = 16;
      if (n == 1024 || rd == wr) {
        /* Use this source only while it carries sound (heard in the last ~2 s). */
        __atomic_store_n(&system_sound_on, heard_ago < 400, __ATOMIC_RELAXED);
        if (heard_ago < 400) orbiscast_audio_feed_f32le(pcm, n * sizeof(float));
        n = 0;
      }
    }
    if (heard_ago >= 400) __atomic_store_n(&system_sound_on, 0, __ATOMIC_RELAXED);
  }
  return NULL;
}
static void system_sound_start(void) {
  static int started;
  pthread_t t;
  if (!started && !pthread_create(&t, NULL, system_sound_loop, NULL)) { started = 1; pthread_detach(t); }
}
#endif
