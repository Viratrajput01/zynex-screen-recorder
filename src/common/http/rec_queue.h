/* Saves frames on their own thread, so a slow disk never stalls video capture. */
#ifndef ZYNEX_REC_QUEUE_H
#define ZYNEX_REC_QUEUE_H
#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#define RQ_LIMIT (48u * 1024u * 1024u)
typedef struct rq_item {
  struct rq_item *next; mp4_writer *w; int kind, key, fps; uint32_t pts; uint64_t at_ms; size_t len;
  unsigned char data[];
} rq_item;
enum { RQ_VIDEO, RQ_AUDIO, RQ_RAW };
static struct {
  pthread_mutex_t lock; pthread_cond_t more, idle;
  rq_item *head, *tail; size_t bytes; int busy, failed, started, err;
} rq = {PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, PTHREAD_COND_INITIALIZER, NULL, NULL, 0, 0, 0, 0, 0};

static void *rq_run(void *arg) {
  (void)arg;
  pthread_mutex_lock(&rq.lock);
  for (;;) {
    while (!rq.head) pthread_cond_wait(&rq.more, &rq.lock);
    rq_item *it = rq.head; rq.head = it->next; if (!rq.head) rq.tail = NULL;
    rq.busy = 1;
    pthread_mutex_unlock(&rq.lock);
    int bad;
    errno = 0;
    if (it->kind == RQ_VIDEO) bad = mp4_video(it->w, it->data, it->len, it->pts, it->key, it->fps);
    else if (it->kind == RQ_AUDIO) bad = mp4_audio(it->w, it->data, it->len, it->at_ms);
    else bad = fwrite(it->data, 1, it->len, it->w->f) != it->len;
    pthread_mutex_lock(&rq.lock);
    rq.bytes -= it->len; rq.busy = 0; if (bad && !rq.failed) { rq.failed = 1; rq.err = errno; }
    zx_free(it, sizeof *it + it->len);
    if (!rq.head) pthread_cond_broadcast(&rq.idle);
  }
  return NULL;
}
/* head is optional data placed before p (SPS and PPS for raw files).
 * Returns 0 when queued, 1 when the disk is too far behind or memory ran out. */
static int rq_push(mp4_writer *w, int kind, const void *head, size_t head_len, const void *p, size_t len,
                   uint32_t pts, int key, int fps, uint64_t at_ms) {
  size_t total = head_len + len;
  rq_item *it = zx_alloc(sizeof *it + total);
  if (!it) return 1;
  *it = (rq_item){NULL, w, kind, key, fps, pts, at_ms, total};
  if (head_len) memcpy(it->data, head, head_len);
  memcpy(it->data + head_len, p, len);
  pthread_mutex_lock(&rq.lock);
  if (!rq.started) {
    pthread_t t;
    if (!pthread_create(&t, NULL, rq_run, NULL)) { pthread_detach(t); rq.started = 1; }
  }
  if (!rq.started || rq.bytes + total > RQ_LIMIT) { pthread_mutex_unlock(&rq.lock); zx_free(it, sizeof *it + total); return 1; }
  if (rq.tail) rq.tail->next = it; else rq.head = it;
  rq.tail = it; rq.bytes += total;
  pthread_cond_signal(&rq.more);
  pthread_mutex_unlock(&rq.lock);
  return 0;
}
static void rq_drain(void) {
  pthread_mutex_lock(&rq.lock);
  while (rq.head || rq.busy) pthread_cond_wait(&rq.idle, &rq.lock);
  pthread_mutex_unlock(&rq.lock);
}
static int rq_failed(int reset) {
  pthread_mutex_lock(&rq.lock);
  int bad = rq.failed; if (reset) rq.failed = 0;
  pthread_mutex_unlock(&rq.lock);
  return bad;
}
#endif
