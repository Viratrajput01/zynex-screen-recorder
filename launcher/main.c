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

static int newest(const void *a, const void *b) { return strcmp(((const rec_t *)b)->name, ((const rec_t *)a)->name); }
static void refresh(uint16_t port) {
  static char buf[20000];
  if (!http_request(port, "GET", "/status.json", buf, sizeof buf)) {
    recording = json_get_bool(buf, "recording", 0);
    rec_secs = json_get_u64(buf, "recording_seconds", 0);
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
/* Internal storage first, then each USB drive that accepts files. */
static void next_location(uint16_t port, char *msg, size_t cap) {
  int cur = !strncmp(where, "/mnt/usb", 8) ? where[8] - '0' : -1;
  char why_not[48] = "";
  for (int i = cur + 1; i < 8; i++) {
    char folder[32], root[16];
    snprintf(root, sizeof root, "/mnt/usb%d", i);
    snprintf(folder, sizeof folder, "%s/Zynex", root);
    /* usb0 is where a single drive normally appears, so keep its reason. */
    if (!set_location(port, folder, i ? NULL : why_not, sizeof why_not) ||
        !set_location(port, root, NULL, 0)) {
      snprintf(msg, cap, "Now saving to USB drive %d.", i);
      return;
    }
  }
  if (set_location(port, "/data/pbs/recordings", NULL, 0)) snprintf(msg, cap, "Couldn't change location.");
  else if (cur >= 0) snprintf(msg, cap, "Now saving to internal storage.");
  else snprintf(msg, cap, "No USB drive found (%s). Use exFAT or FAT32.", why_not[0] ? why_not : "no reply");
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
static void card(uint32_t *fb, float x, float y, float w, float h, uint32_t fill, uint32_t line) {
  xmb_aa_rrect(fb, x, y, w, h, 24, fill, 2, line);
}
static void draw(uint32_t *fb, const xmb_fonts_t *f, int sel, int top, const char *msg) {
  uint32_t white = xmb_rgb(240,244,255), dim = xmb_rgb(140,155,180), blue = xmb_rgb(45,155,255);
  uint32_t panel = xmb_rgb(18,24,42), row = xmb_rgb(22,32,54), line = xmb_rgb(42,56,84), red = xmb_rgb(224,55,66);
  uint32_t bg = xmb_rgb(10,14,27);
  for (int i = 0; i < OC_VIDEO_WIDTH * OC_VIDEO_HEIGHT; i++) fb[i] = bg;
  text_c(fb, f, XMB_FONT_SB_64, 960, 28, white, "ZYNEX");
  text_c(fb, f, XMB_FONT_SB_28, 960, 108, blue, "SCREEN RECORDER");
  xmb_aa_rrect(fb, 90, 160, 1740, 2, 1, line, 0, 0);

  card(fb, 90, 190, 770, 740, panel, line);
  text_c(fb, f, XMB_FONT_SB_36, 475, 215, white, "Capture your screen");
  xmb_aa_disc(fb, 475, 540, 246, sel == 0 ? blue : line);
  xmb_aa_disc(fb, 475, 540, 236, panel);
  xmb_aa_disc(fb, 475, 540, 224, xmb_rgb(255,100,108));
  xmb_aa_disc(fb, 475, 540, 214, red);
  if (recording) xmb_aa_rrect(fb, 450, 370, 50, 50, 8, white, 0, 0);
  else xmb_aa_disc(fb, 475, 395, 28, white);
  text_c(fb, f, XMB_FONT_SB_64, 475, 445, white, recording ? "STOP" : "START");
  text_c(fb, f, XMB_FONT_SB_64, 475, 520, white, "RECORDING");
  text_c(fb, f, XMB_FONT_SB_36, 440, 645, white, "PRESS");
  xmb_aa_disc(fb, 545, 667, 34, white);
  if (enter_is_cross) {
    xmb_aa_seg(fb, 531, 653, 559, 681, 7, xmb_rgb(20,60,140));
    xmb_aa_seg(fb, 559, 653, 531, 681, 7, xmb_rgb(20,60,140));
  } else xmb_aa_ring(fb, 545, 667, 18, 7, red);
  if (recording) {
    char t[64]; snprintf(t, sizeof t, "%02llu:%02llu:%02llu   %s", rec_secs / 3600, rec_secs / 60 % 60,
                         rec_secs % 60, system_sound ? "System sound: on" : sound ? "Game sound: on" : "No sound yet");
    text_c(fb, f, XMB_FONT_SB_28, 475, 800, white, t);
  }
  xmb_aa_rrect(fb, 130, 845, 690, 2, 1, line, 0, 0);
  xmb_draw_text(fb, f, XMB_FONT_REG_20, 130, 857, dim, "SAVED IN", 300);
  xmb_draw_text(fb, f, XMB_FONT_SB_24, 130, 885, white, where, 690);

  card(fb, 900, 190, 930, 740, panel, line);
  xmb_draw_text(fb, f, XMB_FONT_SB_40, 945, 215, white, "My Recordings", 800);
  char count[32]; snprintf(count, sizeof count, "%d recording%s", nrec, nrec == 1 ? "" : "s");
  xmb_draw_text(fb, f, XMB_FONT_REG_22, 945, 272, dim, count, 400);
  if (msg[0]) xmb_draw_text(fb, f, XMB_FONT_SB_24, 945, 880, blue, msg, 840);
  for (int i = top; i < nrec && i < top + ROWS; i++) {
    float y = 315 + (i - top) * 112;
    card(fb, 935, y, 860, 100, row, sel == i + 1 ? blue : line);
    xmb_aa_rrect(fb, 955, y + 18, 64, 64, 14, xmb_rgb(24,62,104), 0, 0);
    xmb_aa_rrect(fb, 968, y + 36, 28, 28, 5, blue, 0, 0);
    for (int k = 0; k < 14; k++) xmb_aa_seg(fb, 996 + k, y + 50 - k * 0.8f, 996 + k, y + 50 + k * 0.8f, 1.5f, blue);
    char when[64] = "", size[48]; unsigned long long epoch = 0;
    if (sscanf(recs[i].name, "zynex-%llu", &epoch) == 1) {
      time_t t = (time_t)epoch; struct tm tm;
      if (gmtime_r(&t, &tm)) strftime(when, sizeof when, "%d %b %Y  %H:%M UTC", &tm);
    }
    snprintf(size, sizeof size, "%.1f MB%s", recs[i].bytes / 1048576.0, recs[i].active ? "  (recording)" : "");
    xmb_draw_text(fb, f, XMB_FONT_SB_28, 1045, y + 16, white, when[0] ? when : recs[i].name, 730);
    xmb_draw_text(fb, f, XMB_FONT_REG_20, 1045, y + 62, dim, size, 730);
  }
  if (!nrec) xmb_draw_text(fb, f, XMB_FONT_REG_22, 945, 330, dim, "No recordings yet.", 800);

  card(fb, 90, 948, 1740, 58, panel, line);
  static const char *keys[5] = {"ENTER", "ARROWS", "TRIANGLE", "SQUARE TWICE", "BACK"};
  static const char *does[5] = {"Start / stop", "Move", "Change location", "Delete", "Exit"};
  float x = 130;
  for (int i = 0; i < 5; i++) {
    xmb_draw_text(fb, f, XMB_FONT_SB_24, x, 963, blue, keys[i], 300);
    x += xmb_measure_text(f, XMB_FONT_SB_24, keys[i]) + 14;
    xmb_draw_text(fb, f, XMB_FONT_REG_22, x, 964, dim, does[i], 300);
    x += xmb_measure_text(f, XMB_FONT_REG_22, does[i]) + 80;
  }
  const char *brand = "YouTube:  ZYNEX (@tech_zynex)";
  float bx = 1830 - xmb_measure_text(f, XMB_FONT_SB_28, brand);
  xmb_draw_text(fb, f, XMB_FONT_SB_28, bx, 1025, white, brand, 900);
  for (int y = 0; y < 42; y++) memcpy(fb + (1020 + y) * OC_VIDEO_WIDTH + (int)bx - 76, yt_icon + y * 60, 240);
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
  int sel = 0, top = 0, armed = -1, was_err = 0;
  uint32_t prev = 0; uint64_t next_poll = 0, msg_until = 0; char msg[96] = "";
  for (;;) {
    uint64_t now = oc_now_ms(); int dirty = 0;
    if (now >= next_poll) {
      refresh(port); next_poll = now + 1000; dirty = 1;
      if (rec_err && !was_err) { snprintf(msg, sizeof msg, "Failed: %s", why); msg_until = now + 5000; }
      was_err = rec_err;
    }
    OrbisPadData d; memset(&d, 0, sizeof d);
    if (pad >= 0 && !scePadReadState(pad, &d)) {
      uint32_t p = d.buttons & ~prev; prev = d.buttons;
      if (p) { dirty = 1; next_poll = now + 300; }
      if (p & back) break;
      if ((p & ORBIS_PAD_BUTTON_DOWN) && sel < nrec) sel++;
      if ((p & ORBIS_PAD_BUTTON_UP) && sel > 0) sel--;
      if (p & ORBIS_PAD_BUTTON_LEFT) sel = 0;
      if ((p & ORBIS_PAD_BUTTON_RIGHT) && !sel && nrec) sel = top + 1;
      if (p & (ORBIS_PAD_BUTTON_UP | ORBIS_PAD_BUTTON_DOWN | ORBIS_PAD_BUTTON_LEFT | ORBIS_PAD_BUTTON_RIGHT)) armed = -1;
      if (p & ok) {
        if (sel == 0) {
          char r[256];
          if (http_request(port, "POST", recording ? "/record/stop" : "/record/start", r, sizeof r))
            snprintf(msg, sizeof msg, "Couldn't %s recording.", recording ? "stop" : "start");
          else snprintf(msg, sizeof msg, recording ? "Saved." : "Recording. Press PS and open your game.");
        } else snprintf(msg, sizeof msg, "To watch: copy to USB and open in Media Player.");
        msg_until = now + 5000; next_poll = now + 300;
      }
      if (p & ORBIS_PAD_BUTTON_TRIANGLE) {
        if (recording) snprintf(msg, sizeof msg, "Stop recording first.");
        else next_location(port, msg, sizeof msg);
        msg_until = now + 4000; sel = 0;
      }
      if ((p & ORBIS_PAD_BUTTON_SQUARE) && sel > 0 && sel <= nrec) {
        if (armed != sel) { armed = sel; snprintf(msg, sizeof msg, "Press Square again to delete."); }
        else {
          char req[256], r[256];
          snprintf(req, sizeof req, "/recordings/%s", recs[sel-1].name);
          snprintf(msg, sizeof msg, http_request(port, "POST", req, r, sizeof r) ? "Couldn't delete." : "Deleted.");
          armed = -1; refresh(port);
        }
        msg_until = now + 4000;
      }
    }
    if (sel > nrec) sel = nrec;
    if (sel > 0) { if (sel - 1 < top) top = sel - 1; if (sel > top + ROWS) top = sel - ROWS; }
    else top = 0;
    if (msg[0] && now > msg_until) { msg[0] = 0; dirty = 1; }
    if (dirty) { draw(ram_fb, &fonts, sel, top, msg); video_present_ram(ram_fb); }
    usleep(16000);
  }
  if (pad >= 0) scePadClose(pad);
  sceSystemServiceLoadExec("exit", NULL);
  return 0;
}
