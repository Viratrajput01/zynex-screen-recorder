#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

#include <orbis/CommonDialog.h>
#include <orbis/Http.h>
#include <orbis/ImeDialog.h>
#include <orbis/MsgDialog.h>
#include <orbis/Net.h>
#include <orbis/Pad.h>
#include <orbis/Ssl.h>
#include <orbis/Sysmodule.h>
#include <orbis/SystemService.h>
#include <orbis/UserService.h>
#include <orbis/VideoOut.h>
#include <orbis/libkernel.h>

#include <time.h>
#include "xmb_gfx.h"

#define OC_VIDEO_WIDTH 1920
#define OC_VIDEO_HEIGHT 1080
#define OC_VIDEO_BYTES (OC_VIDEO_WIDTH * OC_VIDEO_HEIGHT * 4)
#define OC_VIDEO_ALIGN 0x200000
#define OC_HTTP_PORT_BASE 7520
#define OC_HTTP_PORT_SCAN 10
#define OC_ENTER_PATH "/data/GoldHEN/orbiscast_enter"

#ifndef ORBISCAST_VERSION
#define ORBISCAST_VERSION "dev"
#endif

typedef struct {
  int handle;
  int64_t frame;
  OrbisKernelEqueue flip_queue;
  int has_flip_queue;
  void *memory;
  off_t memory_off;
  size_t memory_size;
} oc_video_t;

static oc_video_t g_video = {.handle = -1};

static uint64_t oc_now_ms(void) {
  struct timeval tv;
  gettimeofday(&tv, NULL);
  return (uint64_t)tv.tv_sec * 1000ULL + (uint64_t)(tv.tv_usec / 1000);
}

static int video_init(void) {
  g_video.handle = sceVideoOutOpen(ORBIS_VIDEO_USER_MAIN, ORBIS_VIDEO_OUT_BUS_MAIN, 0, 0);
  if (g_video.handle < 0) return -1;
  g_video.memory_size = (OC_VIDEO_BYTES * 2 + OC_VIDEO_ALIGN - 1) / OC_VIDEO_ALIGN * OC_VIDEO_ALIGN;
  if (sceKernelAllocateDirectMemory(0, sceKernelGetDirectMemorySize(), g_video.memory_size, OC_VIDEO_ALIGN, 3, &g_video.memory_off) < 0) return -1;
  if (sceKernelMapDirectMemory(&g_video.memory, g_video.memory_size, 0x33, 0, g_video.memory_off, OC_VIDEO_ALIGN) < 0) return -1;
  uint32_t *px = (uint32_t *)g_video.memory;
  for (size_t i = 0; i < OC_VIDEO_BYTES * 2 / 4; i++) px[i] = 0xFF08090Au;
  OrbisVideoOutBufferAttribute attr;
  sceVideoOutSetBufferAttribute(&attr, 0x80000000, 1, 0, OC_VIDEO_WIDTH, OC_VIDEO_HEIGHT, OC_VIDEO_WIDTH);
  void *buffers[] = {g_video.memory, (char *)g_video.memory + OC_VIDEO_BYTES};
  if (sceVideoOutRegisterBuffers(g_video.handle, 0, buffers, 2, &attr) < 0) return -1;
  if (sceKernelCreateEqueue(&g_video.flip_queue, "orbiscast flip queue") == 0) {
    sceVideoOutAddFlipEvent(g_video.flip_queue, g_video.handle, 0);
    g_video.has_flip_queue = 1;
  }
  sceVideoOutSetFlipRate(g_video.handle, ORBIS_VIDEO_OUT_FLIP_60HZ);
  return 0;
}

static uint32_t *video_backbuffer(void) {
  return (uint32_t *)((char *)g_video.memory + (g_video.frame % 2) * OC_VIDEO_BYTES);
}

typedef struct {
  int32_t event_num;
  uint8_t is_system_ui_overlaid;
  uint8_t is_in_background_execution;
  uint8_t is_cpu_mode_7cpu_normal;
  uint8_t is_game_live_streaming_on_air;
  uint8_t is_out_of_vr_play_area;
  uint8_t pad[119];
} oc_sys_status_t;

typedef int32_t (*oc_sys_get_status_fn)(oc_sys_status_t *);

static void video_present_ram(const uint32_t *ram_fb) {
  int64_t fid = g_video.frame;
  if (ram_fb) {
    memcpy(video_backbuffer(), ram_fb, OC_VIDEO_BYTES);
  }
  if (sceVideoOutSubmitFlip(g_video.handle, (int)(fid % 2), ORBIS_VIDEO_OUT_FLIP_VSYNC, fid) == 0 &&
      g_video.has_flip_queue) {
    /* Official OpenOrbis flip-event wait (with 100ms timeout so backgrounding never blocks). */
    for (int tries = 0; tries < 4; tries++) {
      OrbisVideoOutFlipStatus fs;
      memset(&fs, 0, sizeof(fs));
      if (sceVideoOutGetFlipStatus(g_video.handle, &fs) != 0 || fs.flipArg == fid) break;
      OrbisKernelEvent evt;
      int cnt = 0;
      OrbisKernelUseconds to = 50000;
      if (sceKernelWaitEqueue(g_video.flip_queue, &evt, 1, &cnt, &to) != 0) break;
    }
  }
  g_video.frame++;
}

static void video_present(void) {
  video_present_ram(NULL);
}

static int copy_file(const char *src, const char *dst) {
  int in = open(src, O_RDONLY);
  if (in < 0) return -1;
  char tmp[512];
  if (snprintf(tmp, sizeof(tmp), "%s.tmp", dst) >= (int)sizeof(tmp)) {
    close(in);
    return -1;
  }
  int out = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0755);
  if (out < 0) {
    close(in);
    return -1;
  }
  char buf[32768];
  ssize_t n;
  while ((n = read(in, buf, sizeof(buf))) > 0) {
    ssize_t off = 0;
    while (off < n) {
      ssize_t w = write(out, buf + off, (size_t)(n - off));
      if (w <= 0) {
        close(in);
        close(out);
        unlink(tmp);
        return -1;
      }
      off += w;
    }
  }
  close(in);
  close(out);
  if (n < 0 || rename(tmp, dst) != 0) {
    unlink(tmp);
    return -1;
  }
  return 0;
}

static void write_enter_assign_file(int enter_cross) {
  int fd = open(OC_ENTER_PATH, O_WRONLY | O_CREAT | O_TRUNC, 0644);
  if (fd >= 0) {
    const char *v = enter_cross ? "cross" : "circle";
    (void)write(fd, v, strlen(v));
    close(fd);
    (void)chmod(OC_ENTER_PATH, 0644);
  }
}

static int register_goldhen_plugin(void) {
  const char *ini = "/data/GoldHEN/plugins.ini";
  const char *entry = "/data/GoldHEN/plugins/orbiscast_audio_tap.prx";
  FILE *f = fopen(ini, "r");
  if (f) {
    char line[512];
    int disabled = 0;
    while (fgets(line, sizeof(line), f)) {
      if (strstr(line, entry)) {
        char *path = line + strspn(line, " \t");
        if (*path == '#' || *path == ';') disabled = 1;
        size_t len = strlen(entry);
        int active = strncmp(path, entry, len) == 0 && !path[len + strspn(path + len, " \t\r\n")];
        if (active) return fclose(f);
      }
    }
    int failed = ferror(f);
    if (fclose(f) || failed) return -1;
    if (disabled) return 1;
  } else if (errno != ENOENT) {
    return -1;
  }
  f = fopen(ini, "a");
  if (!f) return -1;
  int written = fprintf(f, "\n[default]\n%s\n", entry);
  return fclose(f) || written < 0 ? -1 : 0;
}

static int http_request(uint16_t port, const char *method, const char *path, char *body, size_t body_cap) {
  if (body && body_cap > 0) body[0] = '\0';
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) return -1;
  struct timeval tv = {.tv_sec = 1, .tv_usec = 0};
  setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
  setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
  struct sockaddr_in a;
  memset(&a, 0, sizeof(a));
  a.sin_family = AF_INET;
  a.sin_port = htons(port);
  inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
  if (connect(fd, (struct sockaddr *)&a, sizeof(a)) != 0) {
    close(fd);
    return -1;
  }
  char req[256];
  int rn = snprintf(req, sizeof(req),
                    "%s %s HTTP/1.0\r\nHost: 127.0.0.1\r\nContent-Length: 0\r\n\r\n",
                    method, path);
  if (rn > 0) (void)send(fd, req, (size_t)rn, 0);
  char resp[4096];
  size_t got = 0;
  while (got + 1 < sizeof(resp)) {
    ssize_t n = recv(fd, resp + got, sizeof(resp) - 1 - got, 0);
    if (n <= 0) break;
    got += (size_t)n;
  }
  resp[got] = '\0';
  close(fd);
  if (got == 0) return -1;
  const char *sep = strstr(resp, "\r\n\r\n");
  if (body && body_cap > 0) {
    const char *src = sep ? sep + 4 : resp;
    snprintf(body, body_cap, "%s", src);
  }
  return strstr(resp, " 200 ") != NULL ? 0 : -1;
}

static int probe_daemon_port(uint16_t port, int *version_match) {
  if (version_match) *version_match = 1;
  char resp[1024];
  if (http_request(port, "GET", "/rtmp/status", resp, sizeof(resp)) != 0) return 0;
  if (strstr(resp, "\"active\":") == NULL) return 0;
  if (version_match) {
    char needle[64];
    snprintf(needle, sizeof(needle), "\"version\":\"%s\"", ORBISCAST_VERSION);
    *version_match = (strstr(resp, needle) != NULL);
  }
  return 1;
}

static uint16_t find_daemon_port(int *version_match) {
  for (uint16_t p = OC_HTTP_PORT_BASE; p < OC_HTTP_PORT_BASE + OC_HTTP_PORT_SCAN; p++) {
    if (probe_daemon_port(p, version_match)) return p;
  }
  return 0;
}

static int launch_daemon_via_binloader(const char *elf_path, int *binloader_ok, int *version_match) {
  *binloader_ok = 1;
  *version_match = 1;
  uint16_t existing = find_daemon_port(version_match);
  if (existing) return (int)existing;
  int in = open(elf_path, O_RDONLY);
  if (in < 0) return 0;
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) {
    close(in);
    return 0;
  }
  struct sockaddr_in a;
  memset(&a, 0, sizeof(a));
  a.sin_family = AF_INET;
  a.sin_port = htons(9090);
  inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
  if (connect(fd, (struct sockaddr *)&a, sizeof(a)) == 0) {
    char buf[32768];
    ssize_t n;
    while ((n = read(in, buf, sizeof(buf))) > 0) {
      ssize_t off = 0;
      while (off < n) {
        ssize_t w = send(fd, buf + off, (size_t)(n - off), 0);
        if (w <= 0) break;
        off += w;
      }
    }
  } else {
    *binloader_ok = 0;
  }
  close(fd);
  close(in);
  if (!*binloader_ok) return 0;
  for (int i = 0; i < 20; i++) {
    uint16_t port = find_daemon_port(version_match);
    if (port) return (int)port;
    usleep(250000);
  }
  return 0;
}

static int read_problem_summary(int had_before, time_t mtime_before, char *out, size_t cap) {
  if (!out || cap == 0) return 0;
  out[0] = '\0';
  struct stat st;
  if (stat("/data/pbs/ps4/problems.txt", &st) != 0) return 0;
  if (had_before && st.st_mtime == mtime_before) return 0;
  FILE *f = fopen("/data/pbs/ps4/problems.txt", "r");
  if (!f) return 0;
  char line[256], last[256];
  last[0] = '\0';
  while (fgets(line, sizeof(line), f)) {
    size_t len = strlen(line);
    while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) line[--len] = '\0';
    if (strncmp(line, "FATAL ", 6) == 0 || strncmp(line, "SUMMARY ", 8) == 0) {
      snprintf(last, sizeof(last), "%s", line);
    }
  }
  fclose(f);
  if (!last[0]) return 0;
  snprintf(out, cap, "%s", last);
  return 1;
}

static void send_launcher_notify(const char *text) {
  OrbisNotificationRequest req;
  memset(&req, 0, sizeof(req));
  req.type = NotificationRequest;
  req.useIconImageUri = 1;
  req.targetId = -1;
  snprintf(req.message, sizeof(req.message), "%s", text);
  snprintf(req.iconUri, sizeof(req.iconUri), "cxml://psnotification/tex_icon_system");
  (void)sceKernelSendNotificationRequest(0, &req, sizeof(req), 0);
}

static void show_notice(int32_t user_id, const char *text) {
  sceSysmoduleLoadModule(ORBIS_SYSMODULE_MESSAGE_DIALOG);
  if (sceMsgDialogInitialize() < 0) return;
  OrbisMsgDialogUserMessageParam umsg;
  memset(&umsg, 0, sizeof(umsg));
  umsg.buttonType = ORBIS_MSG_DIALOG_BUTTON_TYPE_OK;
  umsg.msg = text;

  OrbisMsgDialogParam param;
  memset(&param, 0, sizeof(param));
  param.baseParam.size = (uint32_t)sizeof(param.baseParam);
  param.baseParam.magic = (uint32_t)(ORBIS_COMMON_DIALOG_MAGIC_NUMBER + (uint64_t)(uintptr_t)&param.baseParam);
  param.size = sizeof(param);
  param.mode = ORBIS_MSG_DIALOG_MODE_USER_MSG;
  param.userMsgParam = &umsg;
  param.userId = user_id;

  if (sceMsgDialogOpen(&param) >= 0) {
    while (sceMsgDialogUpdateStatus() == ORBIS_COMMON_DIALOG_STATUS_RUNNING) {
      video_present();
      usleep(16667);
    }
    sceMsgDialogClose();
  }
  sceMsgDialogTerminate();
}

/* Minimal whitespace-tolerant JSON extractors (handles both compact and pretty-printed Google/Twitch JSON) */
static const char *json_find_val(const char *j, const char *key) {
  if (!j || !key) return NULL;
  char pat[64];
  int plen = snprintf(pat, sizeof(pat), "\"%s\"", key);
  if (plen <= 0) return NULL;
  const char *p = j;
  while ((p = strstr(p, pat)) != NULL) {
    p += plen;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    if (*p == ':') {
      p++;
      while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
      return p;
    }
  }
  return NULL;
}

static int json_get_bool(const char *j, const char *key, int def) {
  const char *p = json_find_val(j, key);
  if (!p) return def;
  if (strncmp(p, "true", 4) == 0) return 1;
  if (strncmp(p, "false", 5) == 0) return 0;
  return def;
}

static uint64_t json_get_u64(const char *j, const char *key, uint64_t def) {
  const char *p = json_find_val(j, key);
  if (!p || *p < '0' || *p > '9') return def;
  return strtoull(p, NULL, 10);
}

static void json_get_str(const char *j, const char *key, char *out, size_t cap) {
  if (!out || cap == 0) return;
  out[0] = '\0';
  const char *p = json_find_val(j, key);
  if (!p || *p != '"') return;
  p++;
  size_t i = 0;
  while (*p && *p != '"' && i + 1 < cap) {
    if (*p == '\\' && p[1]) p++;
    out[i++] = *p++;
  }
  out[i] = '\0';
}

static int http_post_body(uint16_t port, const char *path, const char *ctype,
                          const char *body, char *out, size_t cap) {
  if (out && cap) out[0] = '\0';
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) return -1;
  struct timeval tv = {.tv_sec = 2, .tv_usec = 0};
  setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
  setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
  struct sockaddr_in dst;
  memset(&dst, 0, sizeof(dst));
  dst.sin_family = AF_INET;
  dst.sin_port = htons(port);
  dst.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  if (connect(fd, (struct sockaddr *)&dst, sizeof(dst)) < 0) {
    close(fd);
    return -1;
  }
  size_t blen = body ? strlen(body) : 0;
  char hdr[512];
  int hn = snprintf(hdr, sizeof(hdr),
                    "POST %s HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Type: %s\r\n"
                    "Content-Length: %zu\r\nConnection: close\r\n\r\n",
                    path, ctype ? ctype : "text/plain", blen);
  if (hn > 0) (void)send(fd, hdr, (size_t)hn, 0);
  if (blen > 0) (void)send(fd, body, blen, 0);
  size_t total = 0;
  if (out && cap > 1) {
    ssize_t r;
    while (total + 1 < cap && (r = recv(fd, out + total, cap - 1 - total, 0)) > 0) {
      total += (size_t)r;
    }
    out[total] = '\0';
  }
  close(fd);
  return 0;
}

/* Native PS4 HTTPS client using libSceHttp + libSceSsl */
static int g_net_pool = -1;
static int g_ssl_ctx = -1;
static int g_http_ctx = -1;
static int g_http_tpl = -1;


#define MAX_REC 160
#define ROWS 5
typedef struct { char name[96]; unsigned long long bytes; int active; } rec_t;
static rec_t recs[MAX_REC]; static int nrec;
static char where[256];
static char why[64];
static int sound, system_sound;
static int recording; static unsigned long long rec_secs; static int rec_err;
static unsigned long long rec_bytes;

static int newest(const void *a, const void *b) { return strcmp(((const rec_t *)b)->name, ((const rec_t *)a)->name); }
static void refresh(uint16_t port) {
  static char buf[20000];
  if (!http_request(port, "GET", "/status.json", buf, sizeof buf)) {
    recording = json_get_bool(buf, "recording", 0);
    rec_secs = json_get_u64(buf, "recording_seconds", 0);
    rec_bytes = json_get_u64(buf, "recording_bytes", 0);
    rec_err = json_get_bool(buf, "recording_error", 0);
    json_get_str(buf, "why", why, sizeof why);
    sound = json_get_bool(buf, "sound", 0);
    system_sound = json_get_bool(buf, "system_sound", 0);
  }
  if (!http_request(port, "GET", "/recording/settings", buf, sizeof buf)) json_get_str(buf, "directory", where, sizeof where);
  if (!http_request(port, "GET", "/recordings", buf, sizeof buf)) {
    nrec = 0;
    for (const char *p = buf; nrec < MAX_REC && (p = strchr(p, '{')); p++) {
      rec_t *r = &recs[nrec];
      json_get_str(p, "name", r->name, sizeof r->name);
      r->bytes = json_get_u64(p, "bytes", 0);
      r->active = json_get_bool(p, "active", 0);
      if (r->name[0]) nrec++;
    }
    qsort(recs, nrec, sizeof *recs, newest);
  }
}
static int set_location(uint16_t port, const char *path, char *why_not, size_t cap) {
  char req[128], resp[512];
  snprintf(req, sizeof req, "/recording/settings?path=%s", path);
  int rc = http_request(port, "POST", req, resp, sizeof resp);
  if (rc && why_not && !why_not[0]) json_get_str(resp, "message", why_not, cap);
  if (rc) return -1;
  refresh(port);
  return strcmp(where, path) ? -1 : 0;
}
static void go_internal(uint16_t port, char *msg, size_t cap) {
  snprintf(msg, cap, set_location(port, "/data/pbs/recordings", NULL, 0) ? "Couldn't change location." : "Saving to internal storage.");
}
static void go_usb(uint16_t port, char *msg, size_t cap) {
  char why_not[48] = "";
  for (int i = 0; i < 8; i++) {
    char folder[32], root[16];
    snprintf(root, sizeof root, "/mnt/usb%d", i);
    snprintf(folder, sizeof folder, "%s/Zynex", root);
    if (!set_location(port, folder, i ? NULL : why_not, sizeof why_not) || !set_location(port, root, NULL, 0)) {
      snprintf(msg, cap, "Saving to USB drive.");
      return;
    }
  }
  snprintf(msg, cap, "No USB drive found (%s). Use exFAT or FAT32.", why_not[0] ? why_not : "no reply");
}
static void text_c(uint32_t *fb, const xmb_fonts_t *f, int id, float cx, float y, uint32_t col, const char *s) {
  xmb_draw_text(fb, f, id, cx - xmb_measure_text(f, id, s) / 2, y, col, s, 1800);
}
static int enter_is_cross = 1;
static uint32_t logo[400 * 400];
static uint32_t yt_icon[60 * 42];
static void draw_loading(uint32_t *fb, const xmb_fonts_t *f, float t) {
  uint32_t bg = xmb_rgb(6,20,48);
  for (int i = 0; i < OC_VIDEO_WIDTH * OC_VIDEO_HEIGHT; i++) fb[i] = bg;
  for (int y = 0; y < 400; y++) memcpy(fb + (180 + y) * OC_VIDEO_WIDTH + 760, logo + y * 400, 1600);
  for (int i = 0; i < 12; i++) {
    float a = i * 0.5236f, fade = fmodf(i / 12.0f - t + 100.0f, 1.0f);
    xmb_aa_disc(fb, 960 + 56 * cosf(a), 700 + 56 * sinf(a), 6 + 6 * fade,
                xmb_rgb(20 + 30 * fade, 60 + 180 * fade, 100 + 150 * fade));
  }
  text_c(fb, f, XMB_FONT_SB_36, 960, 820, xmb_rgb(255,255,255), "ZYNEX SCREEN RECORDER");
  text_c(fb, f, XMB_FONT_REG_22, 960, 880, xmb_rgb(140,165,200), "Loading...");
}
typedef struct { int port, ok, match; volatile int done; } boot_t;
static void *boot_thread(void *arg) {
  boot_t *b = arg;
  b->port = launch_daemon_via_binloader("/data/orbiscast/orbiscast-daemon.elf", &b->ok, &b->match);
  b->done = 1;
  return NULL;
}
enum { P_HOME, P_RECS, P_STORAGE, P_SETTINGS };
enum { POP_NONE, POP_VIDEO, POP_SAVE, POP_FPS, POP_QUALITY, POP_RATE };
enum { S_FORMAT, S_FPS, S_QUALITY, S_RATE };
typedef struct { const char *title; int count; const char *names[4], *notes[4], *send[4]; } setting_t;
static const setting_t settings[4] = {
  {"Video output", 3, {".mp4", ".mov", ".h264"}, {NULL, NULL, "Video only, no sound"},
   {"/recording/format?value=mp4", "/recording/format?value=mov", "/recording/format?value=h264"}},
  {"Frame rate", 1, {"60 FPS"}, {NULL}, {"/capture/fps?fps=60"}},
  {"Recording quality", 4, {"1920 x 1080p", "1280 x 720p", "960 x 540p", "640 x 360p"}, {"PS4 Pro only"},
   {"/capture/profile?height=1080", "/capture/profile?height=720", "/capture/profile?height=540", "/capture/profile?height=360"}},
  {"Bitrate", 3, {"High", "Medium", "Low"}, {"15 Mbps, about 110 MB a minute", "8 Mbps, about 60 MB a minute", "4.5 Mbps, about 35 MB a minute"},
   {"/capture/bitrate?kbps=15000", "/capture/bitrate?kbps=8000", "/capture/bitrate?kbps=4500"}},
};
static int chosen[4] = {0, 0, 1, 0};
static int has_1080; /* the recorder offers it only on a PS4 Pro */
static int locked(int which, int value) { return which == S_QUALITY && value == 0 && !has_1080; }
static int pop_setting(int pop) { return pop == POP_VIDEO ? S_FORMAT : pop == POP_FPS ? S_FPS : pop == POP_QUALITY ? S_QUALITY : S_RATE; }
/* The recorder applies changes one at a time, so wait while it is busy. */
static int apply_setting(uint16_t port, int which, int value) {
  char r[512];
  for (int tries = 0; tries < 15; tries++) {
    if (!http_request(port, "POST", settings[which].send[value], r, sizeof r)) return 0;
    usleep(200000);
  }
  return -1;
}
static void load_settings(void) {
  int fd = open("/data/orbiscast/zynex3.cfg", O_RDONLY), v[4];
  if (fd < 0) return;
  unsigned char b[4];
  if (read(fd, b, 4) == 4) {
    for (int i = 0; i < 4; i++) v[i] = b[i] - '0';
    for (int i = 0; i < 4; i++) if (v[i] >= 0 && v[i] < settings[i].count) chosen[i] = v[i];
  }
  close(fd);
}
static void save_settings(void) {
  int fd = open("/data/orbiscast/zynex3.cfg", O_WRONLY | O_CREAT | O_TRUNC, 0644);
  if (fd < 0) return;
  char b[4];
  for (int i = 0; i < 4; i++) b[i] = (char)('0' + chosen[i]);
  if (write(fd, b, 4) != 4) {}
  close(fd);
}
typedef struct { int page, side, sel, top, pop, psel; } nav_t; /* side: focus is on the menu */
#define C(r,g,b) xmb_rgb(r,g,b)
#define WHITE C(242,246,255)
#define CYAN C(34,211,238)
#define DIM C(138,151,180)
#define RED C(239,59,74)
#define PANEL C(19,26,52)
static void box(uint32_t *fb, float x, float y, float w, float h, float r, uint32_t fill, int on) {
  xmb_aa_rrect(fb, x, y, w, h, r, fill, on ? 4 : 0, CYAN);
}
static void txt(uint32_t *fb, const xmb_fonts_t *f, int id, float x, float y, uint32_t c, const char *s) {
  xmb_draw_text(fb, f, id, x, y, c, s, 1400);
}
static void txt_r(uint32_t *fb, const xmb_fonts_t *f, int id, float x, float y, uint32_t c, const char *s) {
  txt(fb, f, id, x - xmb_measure_text(f, id, s), y, c, s);
}
static void cross(uint32_t *fb, float x, float y, float r, uint32_t c) {
  xmb_aa_seg(fb, x - r, y - r, x + r, y + r, 6, c);
  xmb_aa_seg(fb, x + r, y - r, x - r, y + r, 6, c);
}
enum { B_CROSS, B_CIRCLE, B_SQUARE, B_TRIANGLE };
static void psbtn(uint32_t *fb, float x, float y, int kind) {
  xmb_aa_disc(fb, x, y, 19, C(236,240,250));
  if (kind == B_CROSS) {
    xmb_aa_seg(fb, x - 8, y - 8, x + 8, y + 8, 4, C(40,90,200));
    xmb_aa_seg(fb, x + 8, y - 8, x - 8, y + 8, 4, C(40,90,200));
  } else if (kind == B_CIRCLE) xmb_aa_ring(fb, x, y, 10, 4, C(215,50,60));
  else if (kind == B_SQUARE) {
    uint32_t c = C(200,60,150);
    xmb_aa_seg(fb, x - 8, y - 8, x + 8, y - 8, 4, c); xmb_aa_seg(fb, x + 8, y - 8, x + 8, y + 8, 4, c);
    xmb_aa_seg(fb, x + 8, y + 8, x - 8, y + 8, 4, c); xmb_aa_seg(fb, x - 8, y + 8, x - 8, y - 8, 4, c);
  } else {
    uint32_t c = C(30,160,110);
    xmb_aa_seg(fb, x, y - 10, x + 10, y + 7, 4, c); xmb_aa_seg(fb, x + 10, y + 7, x - 10, y + 7, 4, c);
    xmb_aa_seg(fb, x - 10, y + 7, x, y - 10, 4, c);
  }
}
/* A button symbol followed by its action; returns where the next one starts. */
static float hint(uint32_t *fb, const xmb_fonts_t *f, float x, float y, int kind, const char *label) {
  psbtn(fb, x + 19, y, kind);
  txt(fb, f, XMB_FONT_REG_22, x + 50, y - 13, DIM, label);
  return x + 50 + xmb_measure_text(f, XMB_FONT_REG_22, label) + 45;
}
static void draw_row(uint32_t *fb, const xmb_fonts_t *f, int i, float y, int on) {
  box(fb, 480, y, 1380, 90, 18, PANEL, on);
  for (int k = 0; k < 26; k++) xmb_aa_seg(fb, 515 + k, y + 30 + k * 0.57f, 515 + k, y + 60 - k * 0.57f, 1.5f, CYAN);
  char when[64] = "", size[48]; unsigned long long epoch = 0;
  if (sscanf(recs[i].name, "zynex-%llu", &epoch) == 1) {
    time_t t = (time_t)epoch; struct tm tm;
    if (gmtime_r(&t, &tm)) strftime(when, sizeof when, "%d %b %Y  %H:%M UTC", &tm);
  }
  snprintf(size, sizeof size, "%.1f MB%s", recs[i].bytes / 1048576.0, recs[i].active ? "  (recording)" : "");
  txt(fb, f, XMB_FONT_SB_28, 600, y + 27, WHITE, when[0] ? when : recs[i].name);
  txt_r(fb, f, XMB_FONT_REG_22, 1825, y + 32, DIM, size);
}
static void option(uint32_t *fb, const xmb_fonts_t *f, float x, float y, float w, const char *name,
                   const char *sub, int on, int checked) {
  box(fb, x, y, w, 100, 20, on ? C(34,48,92) : PANEL, on);
  txt(fb, f, XMB_FONT_SB_28, x + 35, y + (sub ? 16 : 32), WHITE, name);
  if (sub) txt(fb, f, XMB_FONT_REG_20, x + 35, y + 62, DIM, sub);
  xmb_aa_ring(fb, x + w - 50, y + 50, 15, 4, CYAN);
  if (checked) xmb_aa_disc(fb, x + w - 50, y + 50, 8, CYAN);
}
static void draw(uint32_t *fb, const xmb_fonts_t *f, const nav_t *n, const char *msg) {
  int usb = !strncmp(where, "/mnt/usb", 8);
  const char *usb_path = usb ? where : "/mnt/usb0/Zynex";
  for (int i = 0; i < OC_VIDEO_WIDTH * OC_VIDEO_HEIGHT; i++) fb[i] = C(11,16,32);
  for (int y = 0; y < OC_VIDEO_HEIGHT; y++)
    for (int x = 0; x < 420; x++) fb[y * OC_VIDEO_WIDTH + x] = C(16,24,50);
  for (int y = -110; y < 110; y++)
    for (int x = -110; x < 110; x++)
      if (x * x + y * y < 108 * 108)
        fb[(170 + y) * OC_VIDEO_WIDTH + 210 + x] = logo[((y + 110) * 400 / 220) * 400 + (x + 110) * 400 / 220];
  text_c(fb, f, XMB_FONT_SB_64, 210, 290, WHITE, "ZYNEX");
  text_c(fb, f, XMB_FONT_SB_24, 210, 368, CYAN, "SCREEN RECORDER");
  static const char *menu[3] = {"Record", "Storage", "Settings"};
  int current = n->page == P_STORAGE ? 1 : n->page == P_SETTINGS ? 2 : 0;
  for (int i = 0; i < 3; i++) {
    float y = 432 + i * 100;
    if (i == current) box(fb, 40, y, 340, 76, 18, C(29,78,216), n->side);
    txt(fb, f, XMB_FONT_SB_36, 80, y + 17, WHITE, menu[i]);
  }
  for (int y = 0; y < 42; y++) memcpy(fb + (990 + y) * OC_VIDEO_WIDTH + 24, yt_icon + y * 60, 240);
  txt(fb, f, XMB_FONT_SB_24, 98, 996, WHITE, "ZYNEX  @tech_zynex");
  int sel = n->side ? -1 : n->sel;
  if (n->page == P_HOME) {
    box(fb, 480, 50, 1380, 450, 36, C(26,31,61), 0);
    txt(fb, f, XMB_FONT_SB_64, 560, 100, WHITE, recording ? "Recording" : "Ready to record");
    char line[96] = "Games, home screen and all sound";
    if (recording) snprintf(line, sizeof line, "%02llu:%02llu:%02llu   %s", rec_secs / 3600, rec_secs / 60 % 60, rec_secs % 60,
                            system_sound ? "System sound: on" : sound ? "Game sound: on" : "No sound yet");
    txt(fb, f, XMB_FONT_SB_28, 560, 215, DIM, line);
    if (recording && rec_secs > 2) {
      static unsigned long long last_bytes, last_secs; static double now_rate;
      if (rec_secs < last_secs) last_secs = last_bytes = 0;
      if (rec_secs >= last_secs + 3) {
        now_rate = (rec_bytes - last_bytes) * 8.0 / (rec_secs - last_secs) / 1e6;
        last_secs = rec_secs; last_bytes = rec_bytes;
      }
      char rate[64]; snprintf(rate, sizeof rate, "Video rate: %.1f Mbps now, %.1f average", now_rate, rec_bytes * 8.0 / rec_secs / 1e6);
      txt(fb, f, XMB_FONT_SB_28, 560, 265, CYAN, rate);
    }
    if (!recording && rec_err && why[0]) {
      char stopped[96]; snprintf(stopped, sizeof stopped, "Last recording stopped: %s", why);
      txt(fb, f, XMB_FONT_SB_24, 560, 285, RED, stopped);
    }
    box(fb, 560, 340, 540, 110, 55, RED, sel == 0);
    cross(fb, enter_is_cross ? 630 : -100, 395, 14, WHITE);
    if (!enter_is_cross) xmb_aa_ring(fb, 630, 395, 17, 6, WHITE);
    txt(fb, f, XMB_FONT_SB_28, 680, 378, WHITE, recording ? "STOP RECORDING" : "START RECORDING");
    xmb_aa_ring(fb, 1600, 275, 165, 10, C(80,40,70));
    if (recording) xmb_aa_rrect(fb, 1520, 195, 160, 160, 28, RED, 0, 0);
    else xmb_aa_disc(fb, 1600, 275, 132, RED);
    char count[16]; snprintf(count, sizeof count, "%d  >", nrec);
    const char *k[3] = {"RECORDINGS", "VIDEO", "SAVED TO"}, *v[3] = {count, settings[S_FORMAT].names[chosen[S_FORMAT]], usb ? "USB  >" : "Internal  >"};
    for (int i = 0; i < 3; i++) {
      float x = 480 + i * 470;
      box(fb, x, 525, 440, 145, 24, PANEL, sel == i + 1);
      txt(fb, f, XMB_FONT_REG_22, x + 35, 548, DIM, k[i]);
      txt(fb, f, XMB_FONT_SB_40, x + 35, 595, CYAN, v[i]);
    }
    txt(fb, f, XMB_FONT_SB_28, 480, 695, WHITE, "Recent recordings");
    if (!nrec) txt(fb, f, XMB_FONT_REG_22, 480, 760, DIM, "No recordings yet.");
    for (int i = 0; i < nrec && i < 3; i++) draw_row(fb, f, i, 742 + i * 102, sel == 4 + i);
  } else if (n->page == P_RECS) {
    txt(fb, f, XMB_FONT_SB_64, 480, 60, WHITE, "Recordings");
    char count[32]; snprintf(count, sizeof count, "%d video%s", nrec, nrec == 1 ? "" : "s");
    txt(fb, f, XMB_FONT_REG_22, 480, 160, DIM, count);
    for (int i = n->top; i < nrec && i < n->top + 7; i++) draw_row(fb, f, i, 220 + (i - n->top) * 102, sel == i);
    float hx = hint(fb, f, 480, 1010, enter_is_cross ? B_CROSS : B_CIRCLE, "Open");
    hx = hint(fb, f, hx, 1010, B_SQUARE, "Delete (press twice)");
    hint(fb, f, hx, 1010, enter_is_cross ? B_CIRCLE : B_CROSS, "Back");
  } else if (n->page == P_STORAGE) {
    txt(fb, f, XMB_FONT_SB_64, 480, 60, WHITE, "Storage");
    txt(fb, f, XMB_FONT_REG_22, 480, 160, DIM, "Choose where videos are saved");
    option(fb, f, 480, 240, 1380, "Internal", "/data/pbs/recordings", sel == 0, !usb);
    option(fb, f, 480, 360, 1380, "USB", usb_path, sel == 1, usb);
    box(fb, 480, 520, 1380, 140, 24, PANEL, 0);
    txt(fb, f, XMB_FONT_REG_22, 520, 543, DIM, "CURRENT PATH");
    txt(fb, f, XMB_FONT_SB_36, 520, 595, CYAN, where);
  } else {
    txt(fb, f, XMB_FONT_SB_64, 480, 60, WHITE, "Settings");
    for (int i = 0; i < 4; i++) {
      float y = 220 + i * 130;
      char v[40]; snprintf(v, sizeof v, "%s  >", settings[i].names[chosen[i]]);
      box(fb, 480, y, 1380, 105, 20, PANEL, sel == i);
      txt(fb, f, XMB_FONT_SB_36, 520, y + 32, WHITE, settings[i].title);
      txt_r(fb, f, XMB_FONT_SB_36, 1820, y + 32, CYAN, v);
    }
  }
  if (msg[0]) txt(fb, f, XMB_FONT_SB_24, 480, 1045, CYAN, msg);
  if (n->pop) {
    for (int i = 0; i < OC_VIDEO_WIDTH * OC_VIDEO_HEIGHT; i++) fb[i] = 0xff000000u | ((fb[i] >> 2) & 0x3f3f3f);
    int two = n->pop == POP_SAVE;
    const setting_t *o = two ? NULL : &settings[pop_setting(n->pop)];
    int rows = two ? 2 : o->count;
    float h = 210 + rows * 120, y = 540 - h / 2;
    box(fb, 610, y, 700, h, 32, C(26,31,61), 0);
    txt(fb, f, XMB_FONT_SB_40, 660, y + 40, WHITE, two ? "Save to" : o->title);
    if (two) {
      option(fb, f, 660, y + 125, 600, "Internal", "/data/pbs/recordings", n->psel == 0, !usb);
      option(fb, f, 660, y + 245, 600, "USB", usb_path, n->psel == 1, usb);
    } else for (int i = 0; i < rows; i++)
    {
      int w = pop_setting(n->pop);
      const char *note = w == S_QUALITY && i == 0 && has_1080 ? NULL : o->notes[i];
      option(fb, f, 660, y + 125 + i * 120, 600, o->names[i], note, n->psel == i, chosen[w] == i);
      if (locked(w, i))
        for (int py = (int)y + 129 + i * 120; py < (int)y + 221 + i * 120; py++)
          for (int px = 668; px < 1252; px++) {
            uint32_t *q = &fb[py * OC_VIDEO_WIDTH + px];
            *q = 0xff000000u | (((*q >> 1) & 0x7f7f7f) + 0x0a0d18);
          }
    }
    float hx = hint(fb, f, 810, y + h - 45, enter_is_cross ? B_CROSS : B_CIRCLE, "Select");
    hint(fb, f, hx, y + h - 45, enter_is_cross ? B_CIRCLE : B_CROSS, "Close");
  }
}

int main(void) {
  (void)sceCommonDialogInitialize();
  sceUserServiceInitialize(NULL);

  int32_t enter_assign = 0;
  (void)sceSystemServiceParamGetInt(1000, &enter_assign);
  int enter_cross = (enter_assign == 1);

  mkdir("/data/orbiscast", 0755);
  mkdir("/data/pbs", 0755);
  mkdir("/data/zynex", 0755);
  mkdir("/data/orbiscast/web", 0755);
  mkdir("/data/GoldHEN", 0755);
  mkdir("/data/GoldHEN/plugins", 0755);

  write_enter_assign_file(enter_cross);
  copy_file("/app0/oc_index.html", "/data/orbiscast/web/index.html");
  copy_file("/app0/oc_app.html", "/data/orbiscast/web/app.html");
  copy_file("/app0/oc_overlay.html", "/data/orbiscast/web/overlay.html");
  int audio_install = copy_file("/app0/orbiscast_audio_tap.prx", "/data/GoldHEN/plugins/orbiscast_audio_tap.prx");
  if (!audio_install) audio_install = register_goldhen_plugin();
  if (audio_install > 0) {
    send_launcher_notify("Game sound is disabled in GoldHEN plugins.ini.");
  } else if (audio_install < 0) {
    send_launcher_notify("Game sound plugin installation failed. Check GoldHEN storage and reopen Zynex.");
  }
  copy_file("/app0/orbiscast-daemon.elf", "/data/orbiscast/orbiscast-daemon.elf");

  struct stat prob_before;
  int had_prob_before = (stat("/data/pbs/ps4/problems.txt", &prob_before) == 0);
  boot_t boot = {0, 0, 1, 0};
  int32_t user_id = 0;
  sceUserServiceGetInitialUser(&user_id);
  if (video_init() < 0) {
    send_launcher_notify("Zynex couldn't open the TV display. Please reopen Zynex.");
    sceSystemServiceLoadExec("exit", NULL);
    return 0;
  }

  /* Pre-render static background and bake Inter glyph cache in cached system RAM */
  uint32_t *bg_buf = (uint32_t *)malloc(OC_VIDEO_BYTES);
  uint32_t *ram_fb = (uint32_t *)malloc(OC_VIDEO_BYTES);
  xmb_fonts_t fonts;
  if (!bg_buf || !ram_fb || xmb_fonts_init(&fonts, "/app0/oc_font_reg.ttf", "/app0/oc_font_sb.ttf") != 0) {
    send_launcher_notify("Zynex couldn't initialize display resources.");
    sceSystemServiceLoadExec("exit", NULL);
    return 0;
  }
  int lf = open("/app0/logo.raw", O_RDONLY);
  if (lf >= 0) { if (read(lf, logo, sizeof logo) < 0) {} close(lf); }
  int yf = open("/app0/yt.raw", O_RDONLY);
  if (yf >= 0) { if (read(yf, yt_icon, sizeof yt_icon) < 0) {} close(yf); }
  enter_is_cross = enter_cross;
  draw_loading(ram_fb, &fonts, 0);
  video_present_ram(ram_fb);
  sceSystemServiceHideSplashScreen();
  pthread_t boot_th;
  if (pthread_create(&boot_th, NULL, boot_thread, &boot)) boot_thread(&boot);
  uint64_t began = oc_now_ms();
  while (!boot.done || oc_now_ms() - began < 1500) {
    draw_loading(ram_fb, &fonts, (oc_now_ms() - began) / 1000.0f);
    video_present_ram(ram_fb);
    usleep(16000);
  }
  if (boot.done && boot_th) pthread_join(boot_th, NULL);
  int daemon_port = boot.port, binloader_ok = boot.ok, version_match = boot.match;
  if (daemon_port && !version_match) send_launcher_notify("Restart the PS4 once to finish updating Zynex.");

  if (!daemon_port) {
    if (!binloader_ok) {
      show_notice(user_id,
                  "Zynex couldn't connect to BinLoader on port 9090.\nTurn on BinLoader Server (or Payload Loader) in GoldHEN Settings, then open Zynex again.");
    } else {
      char summary[256], msg[512];
      if (read_problem_summary(had_prob_before, had_prob_before ? prob_before.st_mtime : 0, summary, sizeof(summary))) {
        snprintf(msg, sizeof(msg),
                 "Zynex couldn't start.\n%s\nDisconnect Remote Play if active, or check /data/pbs/ps4/problems.txt.",
                 summary);
      } else {
        snprintf(msg, sizeof(msg),
                 "Zynex daemon exited before starting (no new log written).\nDisconnect Remote Play if active, or check /data/pbs/ps4/problems.txt.");
      }
      show_notice(user_id, msg);
    }
    sceSystemServiceLoadExec("exit", NULL);
    return 0;
  }

  (void)scePadInit();
  int32_t pad = scePadOpen(user_id, ORBIS_PAD_PORT_TYPE_STANDARD, 0, NULL);
  uint32_t ok = enter_cross ? ORBIS_PAD_BUTTON_CROSS : ORBIS_PAD_BUTTON_CIRCLE;
  uint32_t back = enter_cross ? ORBIS_PAD_BUTTON_CIRCLE : ORBIS_PAD_BUTTON_CROSS;
  uint16_t port = (uint16_t)daemon_port;
  load_settings();
  { static char cfg[4096];
    for (int tries = 0; tries < 10 && !has_1080; tries++) {
      if (!http_request(port, "GET", "/config.json", cfg, sizeof cfg)) {
        char *list = strstr(cfg, "\"resolutions\":["), *end = list ? strchr(list, ']') : NULL, *hit = list ? strstr(list, "1080") : NULL;
        if (end) { has_1080 = hit && hit < end; break; }
      }
      usleep(200000);
    }
    if (locked(S_QUALITY, chosen[S_QUALITY])) chosen[S_QUALITY] = 1;
  }
  for (int i = 0; i < 4; i++) apply_setting(port, i, chosen[i]);
  nav_t n = {P_HOME, 0, 0, 0, POP_NONE, 0};
  int armed = -1, was_err = 0;
  uint32_t prev = 0; uint64_t next_poll = 0, msg_until = 0; char msg[128] = "";
#define SAY(...) do { snprintf(msg, sizeof msg, __VA_ARGS__); msg_until = now + 5000; } while (0)
  for (;;) {
    uint64_t now = oc_now_ms(); int dirty = 0;
    if (now >= next_poll) {
      refresh(port); next_poll = now + 1000; dirty = 1;
      if (rec_err && !was_err) SAY("Failed: %s", why);
      was_err = rec_err;
    }
    OrbisPadData d; memset(&d, 0, sizeof d);
    if (pad >= 0 && !scePadReadState(pad, &d)) {
      uint32_t p = d.buttons & ~prev; prev = d.buttons;
      int up = !!(p & ORBIS_PAD_BUTTON_UP), down = !!(p & ORBIS_PAD_BUTTON_DOWN);
      int left = !!(p & ORBIS_PAD_BUTTON_LEFT), right = !!(p & ORBIS_PAD_BUTTON_RIGHT);
      if (p) dirty = 1;
      if (up || down || left || right) armed = -1;
      if (n.pop) {
        int rows = n.pop == POP_SAVE ? 2 : settings[pop_setting(n.pop)].count;
        if (up && n.psel > 0) n.psel--;
        if (down && n.psel + 1 < rows) n.psel++;
        if (p & back) n.pop = POP_NONE;
        else if (p & ok) {
          if (recording) SAY("Stop recording first.");
          else if (n.pop == POP_SAVE) { if (n.psel) go_usb(port, msg, sizeof msg); else go_internal(port, msg, sizeof msg); msg_until = now + 5000; }
          else {
            int w = pop_setting(n.pop);
            if (locked(w, n.psel)) { SAY("1080p needs a PS4 Pro."); goto keys_done; }
            if (apply_setting(port, w, n.psel)) SAY("Couldn't change %s.", settings[w].title);
            else { chosen[w] = n.psel; save_settings(); SAY("%s: %s", settings[w].title, settings[w].names[n.psel]); }
          }
          n.pop = POP_NONE; next_poll = now;
        }
      keys_done:;
      } else if (n.side) {
        int at = n.page == P_STORAGE ? 1 : n.page == P_SETTINGS ? 2 : 0;
        if (up && at > 0) at--;
        if (down && at < 2) at++;
        if (up || down) { n.page = at == 1 ? P_STORAGE : at == 2 ? P_SETTINGS : P_HOME; n.sel = n.top = 0; }
        if (right || (p & ok)) { n.side = 0; n.sel = 0; }
        if (p & back) break;
      } else {
        int items = n.page == P_HOME ? 4 + (nrec < 3 ? nrec : 3) : n.page == P_RECS ? nrec : n.page == P_STORAGE ? 2 : 4;
        if (n.page == P_HOME) {
          int card = n.sel >= 1 && n.sel <= 3;
          if (down) n.sel = n.sel == 0 ? 1 : card ? (items > 4 ? 4 : n.sel) : (n.sel + 1 < items ? n.sel + 1 : n.sel);
          if (up) n.sel = card ? 0 : n.sel > 4 ? n.sel - 1 : n.sel == 4 ? 1 : n.sel;
          if (right && card && n.sel < 3) n.sel++;
          if (left) { if (card && n.sel > 1) n.sel--; else n.side = 1; }
        } else {
          if (down && n.sel + 1 < items) n.sel++;
          if (up && n.sel > 0) n.sel--;
          if (left) n.side = 1;
        }
        if (p & back) { if (n.page == P_HOME) break; n.page = P_HOME; n.sel = n.top = 0; }
        else if (p & ok) {
          if (n.page == P_HOME) {
            if (n.sel == 0) {
              char r[256];
              if (http_request(port, "POST", recording ? "/record/stop" : "/record/start", r, sizeof r))
                SAY("Couldn't %s recording.", recording ? "stop" : "start");
              else SAY(recording ? "Saved." : "Recording. Press PS to leave the app.");
              next_poll = now + 300;
            } else if (n.sel == 1) { n.page = P_RECS; n.sel = n.top = 0; }
            else { n.pop = n.sel == 3 ? POP_SAVE : POP_VIDEO; n.psel = n.sel == 3 ? !strncmp(where, "/mnt/usb", 8) : chosen[S_FORMAT]; }
          } else if (n.page == P_RECS) { if (nrec) { n.pop = POP_VIDEO; n.psel = chosen[S_FORMAT]; } }
          else if (n.page == P_STORAGE) {
            if (recording) SAY("Stop recording first.");
            else { if (n.sel) go_usb(port, msg, sizeof msg); else go_internal(port, msg, sizeof msg); msg_until = now + 5000; next_poll = now; }
          } else { n.pop = n.sel == 0 ? POP_VIDEO : n.sel == 1 ? POP_FPS : n.sel == 2 ? POP_QUALITY : POP_RATE; n.psel = chosen[pop_setting(n.pop)]; }
        }
        if ((p & ORBIS_PAD_BUTTON_SQUARE) && n.page == P_RECS && n.sel < nrec) {
          if (armed != n.sel) { armed = n.sel; SAY("Press Square again to delete."); }
          else {
            char req[256], r[256];
            snprintf(req, sizeof req, "/recordings/%s", recs[n.sel].name);
            SAY(http_request(port, "DELETE", req, r, sizeof r) ? "Couldn't delete." : "Deleted.");
            armed = -1; refresh(port);
          }
        }
      }
    }
    if (n.page == P_RECS) {
      if (n.sel >= nrec) n.sel = nrec ? nrec - 1 : 0;
      if (n.sel < n.top) n.top = n.sel;
      if (n.sel >= n.top + 7) n.top = n.sel - 6;
    }
    if (msg[0] && now > msg_until) { msg[0] = 0; dirty = 1; }
    if (dirty) { draw(ram_fb, &fonts, &n, msg); video_present_ram(ram_fb); }
    usleep(16000);
  }
  if (pad >= 0) scePadClose(pad);
  sceSystemServiceLoadExec("exit", NULL);
  return 0;
}
