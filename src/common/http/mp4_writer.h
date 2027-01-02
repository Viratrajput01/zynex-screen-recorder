/* H.264 + AAC-LC (48 kHz stereo) to MP4. moov is written when recording stops. */
#ifndef ORBISCAST_MP4_WRITER_H
#define ORBISCAST_MP4_WRITER_H
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
/* Index memory comes straight from the kernel: the small process heap runs
 * out a few minutes into a recording. */
static void *zx_alloc(size_t n) {
  void *p = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
  return p == MAP_FAILED ? NULL : p;
}
static void zx_free(void *p, size_t n) { if (p) munmap(p, n); }
static void *zx_grow(void *old, size_t old_n, size_t n) {
  void *p = zx_alloc(n);
  if (p && old) { memcpy(p, old, old_n); munmap(old, old_n); }
  return p;
}

typedef struct { uint64_t off; uint32_t size, dur; uint8_t key; } mp4_sample;
typedef struct { mp4_sample *s; size_t n, cap; uint64_t total; } mp4_track;
typedef struct {
  FILE *f; mp4_track v, a; uint64_t pos; uint32_t last_pts; int error;
} mp4_writer;
typedef struct { uint8_t *d; size_t n, cap; int error; } mp4_buf;

static void mp4_put(mp4_buf *b, const void *p, size_t n) {
  if (b->error) return;
  if (b->n + n > b->cap) {
    size_t cap = (b->n + n) * 2 + 65536;
    uint8_t *d = zx_grow(b->d, b->cap, cap);
    if (!d) { b->error = 1; return; }
    b->d = d; b->cap = cap;
  }
  if (p) memcpy(b->d + b->n, p, n); else memset(b->d + b->n, 0, n);
  b->n += n;
}
static void mp4_u8(mp4_buf *b, unsigned v) { uint8_t x = (uint8_t)v; mp4_put(b, &x, 1); }
static void mp4_u16(mp4_buf *b, unsigned v) { mp4_u8(b, v >> 8); mp4_u8(b, v); }
static void mp4_u32(mp4_buf *b, uint32_t v) { mp4_u16(b, v >> 16); mp4_u16(b, v & 0xffff); }
static void mp4_u64(mp4_buf *b, uint64_t v) { mp4_u32(b, (uint32_t)(v >> 32)); mp4_u32(b, (uint32_t)v); }
static size_t mp4_box(mp4_buf *b, const char *type) {
  size_t at = b->n; mp4_u32(b, 0); mp4_put(b, type, 4); return at;
}
static void mp4_end(mp4_buf *b, size_t at) {
  if (b->error) return;
  uint32_t n = (uint32_t)(b->n - at);
  for (int i = 0; i < 4; i++) b->d[at + i] = (uint8_t)(n >> (24 - 8 * i));
}
static void mp4_matrix(mp4_buf *b) {
  const uint32_t m[9] = {0x10000,0,0, 0,0x10000,0, 0,0,0x40000000};
  for (int i = 0; i < 9; i++) mp4_u32(b, m[i]);
}

static int mp4_open(mp4_writer *w, FILE *f, int mov) {
  memset(w, 0, sizeof *w);
  w->f = f;
  /* ftyp, then an mdat with a 64-bit size that is patched on close. */
  uint8_t head[] = {
    0,0,0,32,'f','t','y','p','i','s','o','m',0,0,2,0,
    'i','s','o','m','i','s','o','2','a','v','c','1','m','p','4','1',
    0,0,0,1,'m','d','a','t',0,0,0,0,0,0,0,0};
  if (mov) { memcpy(head + 8, "qt  ", 4); memcpy(head + 16, "qt  qt  qt  qt  ", 16); }
  w->pos = sizeof head;
  return fwrite(head, 1, sizeof head, f) != sizeof head;
}
static mp4_sample *mp4_add(mp4_track *t) {
  if (t->n == t->cap) {
    size_t cap = t->cap ? t->cap * 2 : 4096;
    mp4_sample *s = zx_grow(t->s, t->cap * sizeof *s, cap * sizeof *s);
    if (!s) return NULL;
    t->s = s; t->cap = cap;
  }
  return &t->s[t->n++];
}
static size_t mp4_start(const uint8_t *p, size_t len, size_t i) {
  for (; i + 2 < len; i++) if (!p[i] && !p[i+1] && p[i+2] == 1) return i;
  return len;
}
/* One Annex B access unit; pts is in 90 kHz units. */
static int mp4_video(mp4_writer *w, const uint8_t *p, size_t len, uint32_t pts, int key, int fps) {
  uint64_t off = w->pos; uint32_t size = 0, frame = 90000u / (fps > 0 ? fps : 60);
  for (size_t i = mp4_start(p, len, 0); i < len;) {
    size_t begin = i + 3, next = mp4_start(p, len, begin), end = next;
    while (end > begin && !p[end-1]) end--;
    if (end > begin && (p[begin] & 31) != 9) {
      uint32_t n = (uint32_t)(end - begin);
      uint8_t h[4] = {n >> 24, n >> 16, n >> 8, n};
      if (fwrite(h, 1, 4, w->f) != 4 || fwrite(p + begin, 1, n, w->f) != n) return w->error = 1;
      size += n + 4;
    }
    i = next;
  }
  if (!size) return 0;
  if (w->v.n) {
    uint32_t d = pts - w->last_pts;
    if (!d || d > 90000u * 5) d = frame;
    w->v.total += d - w->v.s[w->v.n-1].dur;
    w->v.s[w->v.n-1].dur = d;
  }
  mp4_sample *s = mp4_add(&w->v);
  if (!s) return w->error = 1;
  *s = (mp4_sample){off, size, frame, (uint8_t)key};
  w->v.total += frame; w->last_pts = pts; w->pos += size;
  return 0;
}
/* One raw AAC frame. at_ms is the time since the first video frame; it keeps
 * sound in step when the game is silent or closed for a while. */
static int mp4_audio(mp4_writer *w, const uint8_t *p, size_t len, uint64_t at_ms) {
  if (!w->v.n) return 0;
  uint64_t at = at_ms * 48;
  if (at > w->a.total + 9600) {
    uint32_t gap = (uint32_t)(at - w->a.total);
    if (!w->a.n) {
      /* Leading silence: stretch nothing, emit a silent stereo AAC-LC frame. */
      static const uint8_t silent[] = {0x21,0x10,0x04,0x60,0x8c,0x1c};
      mp4_sample *s = mp4_add(&w->a);
      if (!s || fwrite(silent, 1, sizeof silent, w->f) != sizeof silent) return w->error = 1;
      *s = (mp4_sample){w->pos, sizeof silent, gap, 1};
      w->pos += sizeof silent;
    } else w->a.s[w->a.n-1].dur += gap;
    w->a.total += gap;
  }
  mp4_sample *s = mp4_add(&w->a);
  if (!s || fwrite(p, 1, len, w->f) != len) return w->error = 1;
  *s = (mp4_sample){w->pos, (uint32_t)len, 1024, 1};
  w->a.total += 1024; w->pos += len;
  return 0;
}

static void mp4_trak(mp4_buf *b, const mp4_track *t, int audio, int width, int height,
                     const uint8_t *sps, size_t sps_len, const uint8_t *pps, size_t pps_len) {
  uint32_t scale = audio ? 48000 : 90000;
  size_t trak = mp4_box(b, "trak"), x = mp4_box(b, "tkhd");
  mp4_u32(b, 3); mp4_u32(b, 0); mp4_u32(b, 0); mp4_u32(b, audio ? 2 : 1); mp4_u32(b, 0);
  mp4_u32(b, (uint32_t)(t->total * 1000 / scale)); mp4_put(b, NULL, 8);
  mp4_u16(b, 0); mp4_u16(b, 0); mp4_u16(b, audio ? 0x100 : 0); mp4_u16(b, 0); mp4_matrix(b);
  mp4_u32(b, audio ? 0 : (uint32_t)width << 16); mp4_u32(b, audio ? 0 : (uint32_t)height << 16);
  mp4_end(b, x);
  size_t mdia = mp4_box(b, "mdia"); x = mp4_box(b, "mdhd");
  mp4_u32(b, 0x01000000); mp4_u64(b, 0); mp4_u64(b, 0); mp4_u32(b, scale); mp4_u64(b, t->total);
  mp4_u16(b, 0x55c4); mp4_u16(b, 0); mp4_end(b, x);
  x = mp4_box(b, "hdlr"); mp4_u32(b, 0); mp4_u32(b, 0); mp4_put(b, audio ? "soun" : "vide", 4);
  mp4_put(b, NULL, 13); mp4_end(b, x);
  size_t minf = mp4_box(b, "minf");
  x = mp4_box(b, audio ? "smhd" : "vmhd"); mp4_u32(b, audio ? 0 : 1); mp4_put(b, NULL, audio ? 4 : 8); mp4_end(b, x);
  size_t dinf = mp4_box(b, "dinf"); x = mp4_box(b, "dref"); mp4_u32(b, 0); mp4_u32(b, 1);
  size_t url = mp4_box(b, "url "); mp4_u32(b, 1); mp4_end(b, url); mp4_end(b, x); mp4_end(b, dinf);
  size_t stbl = mp4_box(b, "stbl"), stsd = mp4_box(b, "stsd"); mp4_u32(b, 0); mp4_u32(b, 1);
  if (audio) {
    x = mp4_box(b, "mp4a"); mp4_put(b, NULL, 6); mp4_u16(b, 1); mp4_put(b, NULL, 8);
    mp4_u16(b, 2); mp4_u16(b, 16); mp4_u32(b, 0); mp4_u32(b, 48000u << 16);
    size_t esds = mp4_box(b, "esds"); mp4_u32(b, 0);
    static const uint8_t es[] = {3,25,0,2,0, 4,17,0x40,0x15,0,0,0,0,1,0xf4,0,0,1,0xf4,0, 5,2,0x11,0x90, 6,1,2};
    mp4_put(b, es, sizeof es); mp4_end(b, esds); mp4_end(b, x);
  } else {
    x = mp4_box(b, "avc1"); mp4_put(b, NULL, 6); mp4_u16(b, 1); mp4_put(b, NULL, 16);
    mp4_u16(b, width); mp4_u16(b, height); mp4_u32(b, 0x480000); mp4_u32(b, 0x480000);
    mp4_u32(b, 0); mp4_u16(b, 1); mp4_put(b, NULL, 32); mp4_u16(b, 24); mp4_u16(b, 0xffff);
    size_t c = mp4_box(b, "avcC");
    mp4_u8(b, 1); mp4_put(b, sps + 1, 3); mp4_u8(b, 0xff); mp4_u8(b, 0xe1);
    mp4_u16(b, sps_len); mp4_put(b, sps, sps_len); mp4_u8(b, 1); mp4_u16(b, pps_len); mp4_put(b, pps, pps_len);
    mp4_end(b, c); mp4_end(b, x);
  }
  mp4_end(b, stsd);
  x = mp4_box(b, "stts"); mp4_u32(b, 0); mp4_u32(b, (uint32_t)t->n);
  for (size_t i = 0; i < t->n; i++) { mp4_u32(b, 1); mp4_u32(b, t->s[i].dur); }
  mp4_end(b, x);
  if (!audio) {
    x = mp4_box(b, "stss"); mp4_u32(b, 0); size_t count = b->n, keys = 0; mp4_u32(b, 0);
    for (size_t i = 0; i < t->n; i++) if (t->s[i].key) { mp4_u32(b, (uint32_t)i + 1); keys++; }
    if (!b->error) for (int i = 0; i < 4; i++) b->d[count+i] = (uint8_t)(keys >> (24 - 8*i));
    mp4_end(b, x);
  }
  x = mp4_box(b, "stsc"); mp4_u32(b, 0); mp4_u32(b, 1); mp4_u32(b, 1); mp4_u32(b, 1); mp4_u32(b, 1); mp4_end(b, x);
  x = mp4_box(b, "stsz"); mp4_u32(b, 0); mp4_u32(b, 0); mp4_u32(b, (uint32_t)t->n);
  for (size_t i = 0; i < t->n; i++) mp4_u32(b, t->s[i].size);
  mp4_end(b, x);
  x = mp4_box(b, "co64"); mp4_u32(b, 0); mp4_u32(b, (uint32_t)t->n);
  for (size_t i = 0; i < t->n; i++) mp4_u64(b, t->s[i].off);
  mp4_end(b, x);
  mp4_end(b, stbl); mp4_end(b, minf); mp4_end(b, mdia); mp4_end(b, trak);
}

/* Writes the index. Does not close the FILE. Returns non-zero on failure. */
static int mp4_finish(mp4_writer *w, int width, int height,
                      const uint8_t *sps, size_t sps_len, const uint8_t *pps, size_t pps_len) {
  mp4_buf b = {0}; int bad = 1;
  if (w->v.n && sps_len >= 4 && pps_len) {
    size_t moov = mp4_box(&b, "moov"), x = mp4_box(&b, "mvhd");
    uint64_t ms = w->v.total / 90;
    if (w->a.total / 48 > ms) ms = w->a.total / 48;
    mp4_u32(&b, 0); mp4_u32(&b, 0); mp4_u32(&b, 0); mp4_u32(&b, 1000); mp4_u32(&b, (uint32_t)ms);
    mp4_u32(&b, 0x10000); mp4_u16(&b, 0x100); mp4_put(&b, NULL, 10); mp4_matrix(&b);
    mp4_put(&b, NULL, 24); mp4_u32(&b, 3); mp4_end(&b, x);
    mp4_trak(&b, &w->v, 0, width, height, sps, sps_len, pps, pps_len);
    if (w->a.n) mp4_trak(&b, &w->a, 1, width, height, sps, sps_len, pps, pps_len);
    mp4_end(&b, moov);
    uint8_t size[8]; uint64_t mdat = w->pos - 32;
    for (int i = 0; i < 8; i++) size[i] = (uint8_t)(mdat >> (56 - 8*i));
    bad = b.error || fseeko(w->f, (off_t)w->pos, SEEK_SET) || fwrite(b.d, 1, b.n, w->f) != b.n ||
          fseeko(w->f, 40, SEEK_SET) || fwrite(size, 1, 8, w->f) != 8;
  }
  zx_free(b.d, b.cap); zx_free(w->v.s, w->v.cap * sizeof *w->v.s); zx_free(w->a.s, w->a.cap * sizeof *w->a.s);
  memset(&w->v, 0, sizeof w->v); memset(&w->a, 0, sizeof w->a);
  return bad || w->error;
}
#endif
