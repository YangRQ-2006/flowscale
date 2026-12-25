/*
 * cfss_offline - offline frame-generation / super-resolution pipeline test.
 *
 * Reads two 256x256x3 float32 RGB frames (or generates a synthetic pair),
 * asks the qnn_runner daemon for optical flow (128x64x2), warps/blends an
 * intermediate frame on CPU, then asks the daemon for SR x2 (512x512x3).
 *
 * Build (cloud, NDK r27b):
 *   $NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android30-clang \
 *     -O2 -std=gnu11 cfss_offline.c -o cfss_offline -lm
 *
 * Usage:
 *   cfss_offline --ipc /data/local/tmp/cfss_qnn_state/<pkg>/qnn_runner_<pkg>.sock \
 *                --synth --out /data/local/tmp/cfss_offline_out
 *   cfss_offline --ipc <sock> --prev a.raw --next b.raw --out prefix
 */
#include <errno.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <dirent.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

static double now_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

static float clampf(float v, float lo, float hi) {
  if (v < lo) return lo;
  if (v > hi) return hi;
  return v;
}

static float get_px(const float* img, int w, int h, int x, int y, int c) {
  if (x < 0) x = 0;
  if (x >= w) x = w - 1;
  if (y < 0) y = 0;
  if (y >= h) y = h - 1;
  return img[((size_t)y * (size_t)w + (size_t)x) * 3u + (size_t)c];
}

/* bilinear sample at pixel-center coordinates (x,y) in image pixels */
static float sample_bilinear(const float* img, int w, int h, float x, float y, int c) {
  float x0 = floorf(x), y0 = floorf(y);
  float fx = x - x0, fy = y - y0;
  int ix = (int)x0, iy = (int)y0;
  float p00 = get_px(img, w, h, ix, iy, c);
  float p10 = get_px(img, w, h, ix + 1, iy, c);
  float p01 = get_px(img, w, h, ix, iy + 1, c);
  float p11 = get_px(img, w, h, ix + 1, iy + 1, c);
  float a = p00 * (1.0f - fx) + p10 * fx;
  float b = p01 * (1.0f - fx) + p11 * fx;
  return a * (1.0f - fy) + b * fy;
}

/* bilinear resize from src(w,h) to dst(dw,dh) with pixel-center mapping */
static void resize_bilinear(const float* src, int w, int h, float* dst, int dw, int dh) {
  for (int y = 0; y < dh; y++) {
    float sy = ((float)y + 0.5f) * (float)h / (float)dh - 0.5f;
    for (int x = 0; x < dw; x++) {
      float sx = ((float)x + 0.5f) * (float)w / (float)dw - 0.5f;
      for (int c = 0; c < 3; c++) {
        dst[((size_t)y * (size_t)dw + (size_t)x) * 3u + (size_t)c] =
            sample_bilinear(src, w, h, sx, sy, c);
      }
    }
  }
}

static int read_raw(const char* path, float** out, size_t want_floats) {
  FILE* f = fopen(path, "rb");
  if (!f) {
    fprintf(stderr, "open %s: %s\n", path, strerror(errno));
    return -1;
  }
  fseek(f, 0, SEEK_END);
  long len = ftell(f);
  fseek(f, 0, SEEK_SET);
  size_t need = want_floats * sizeof(float);
  if (len < 0 || (size_t)len < need) {
    fprintf(stderr, "%s too small: %ld < %zu\n", path, len, need);
    fclose(f);
    return -1;
  }
  float* buf = (float*)malloc(need);
  if (!buf) { fclose(f); return -1; }
  if (fread(buf, 1, need, f) != need) {
    free(buf); fclose(f); return -1;
  }
  fclose(f);
  *out = buf;
  return 0;
}

static int write_raw(const char* path, const float* buf, size_t floats) {
  FILE* f = fopen(path, "wb");
  if (!f) {
    fprintf(stderr, "create %s: %s\n", path, strerror(errno));
    return -1;
  }
  size_t n = fwrite(buf, sizeof(float), floats, f);
  fclose(f);
  return n == floats ? 0 : -1;
}

static int write_ppm(const char* path, const float* img, int w, int h) {
  FILE* f = fopen(path, "wb");
  if (!f) return -1;
  fprintf(f, "P6\n%d %d\n255\n", w, h);
  unsigned char* row = (unsigned char*)malloc((size_t)w * 3u);
  if (!row) { fclose(f); return -1; }
  for (int y = 0; y < h; y++) {
    for (int x = 0; x < w; x++) {
      for (int c = 0; c < 3; c++) {
        float v = img[((size_t)y * (size_t)w + (size_t)x) * 3u + (size_t)c];
        row[x * 3 + c] = (unsigned char)lrintf(clampf(v, 0.0f, 1.0f) * 255.0f);
      }
    }
    fwrite(row, 1, (size_t)w * 3u, f);
  }
  free(row);
  fclose(f);
  return 0;
}

/* ---- persistent daemon client, with an optional shared-memory fast path ----
 * file mode : write the raw file, send "sr <in> <out>", read the raw file back
 * shm  mode : memcpy into a shared mapping, send "sr_mem <file>", memcpy out
 * Either way the connection is opened once and reused for every call. */
typedef struct {
  const char* sock;
  int fd;
  int shm;
  char dir[512];
  void* sr_map; size_t sr_len;
  void* fl_map; size_t fl_len;
} ipc_t;


static int ipc_open(ipc_t* c, const char* sock, int shm, const char* dir) {
  memset(c, 0, sizeof(*c));
  c->sock = sock;
  c->shm = shm;
  snprintf(c->dir, sizeof(c->dir), "%s", dir && *dir ? dir : "/data/local/tmp/cfss_shm");
  c->fd = socket(AF_UNIX, SOCK_STREAM, 0);
  if (c->fd < 0) return -1;
  struct sockaddr_un addr;
  memset(&addr, 0, sizeof(addr));
  addr.sun_family = AF_UNIX;
  if (strlen(sock) >= sizeof(addr.sun_path)) { close(c->fd); c->fd = -1; return -1; }
  snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", sock);
  if (connect(c->fd, (struct sockaddr*)&addr, sizeof(addr)) != 0) {
    fprintf(stderr, "connect %s: %s\n", sock, strerror(errno));
    close(c->fd); c->fd = -1; return -1;
  }
  if (shm) mkdir(c->dir, 0775);
  return 0;
}

static void ipc_close(ipc_t* c) {
  if (c->fd >= 0) {
    send(c->fd, "bye\n", 4, 0);
    char t[32];
    recv(c->fd, t, sizeof(t), 0);
    close(c->fd);
    c->fd = -1;
  }
  if (c->sr_map) munmap(c->sr_map, c->sr_len);
  if (c->fl_map) munmap(c->fl_map, c->fl_len);
  c->sr_map = c->fl_map = NULL; c->sr_len = c->fl_len = 0;
}

/* send one command on the open connection and read exactly one line back */
static int ipc_cmd(ipc_t* c, const char* cmd, char* resp, size_t resp_size) {
  if (c->fd < 0) { fprintf(stderr, "ipc: not connected\n"); return -1; }
  char line[1600];
  int n = snprintf(line, sizeof(line), "%s\n", cmd);
  if (send(c->fd, line, (size_t)n, 0) != n) { fprintf(stderr, "ipc: send failed\n"); return -1; }
  size_t got = 0;
  while (got + 1 < resp_size) {
    ssize_t r = recv(c->fd, resp + got, resp_size - 1 - got, 0);
    if (r <= 0) { if (errno == EINTR) continue; return -1; }
    got += (size_t)r;
    resp[got] = 0;
    if (memchr(resp, '\n', got)) break;
  }
  return got ? 0 : -1;
}

static int shm_map(void** map, size_t* len, const char* path, size_t need) {
  if (*map && *len >= need) return 0;
  if (*map) { munmap(*map, *len); *map = NULL; *len = 0; }
  int fd = open(path, O_RDWR | O_CREAT, 0666);
  if (fd < 0) { fprintf(stderr, "shm open %s: %s\n", path, strerror(errno)); return -1; }
  if (ftruncate(fd, (off_t)need) != 0) {
    /* the daemon may own a larger mapping; only fail when the file is too small */
    struct stat stt;
    if (fstat(fd, &stt) != 0 || (size_t)stt.st_size < need) {
      fprintf(stderr, "shm ftruncate %s: %s\n", path, strerror(errno)); close(fd); return -1;
    }
  }
  void* a = mmap(NULL, need, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  close(fd);
  if (a == MAP_FAILED) { fprintf(stderr, "shm mmap %s: %s\n", path, strerror(errno)); return -1; }
  *map = a; *len = need;
  return 0;
}

/* SR: in = 256x256x3 floats, out = 512x512x3 floats */
static int qnn_sr(ipc_t* c, const float* in, size_t in_f, float* out, size_t out_f,
                  const char* in_path, const char* out_path, double* daemon_ms, char* resp, size_t rn) {
  char cmd[1200];
  if (c->shm) {
    char shm[700];
    snprintf(shm, sizeof(shm), "%s/cfss_offline_sr.bin", c->dir);
    size_t need = (in_f + out_f) * sizeof(float);
    if (shm_map(&c->sr_map, &c->sr_len, shm, need) != 0) return 1;
    memcpy(c->sr_map, in, in_f * sizeof(float));
    snprintf(cmd, sizeof(cmd), "sr_mem %s", shm);
    if (ipc_cmd(c, cmd, resp, rn) != 0 || strncmp(resp, "ok", 2) != 0) return 1;
    memcpy(out, (const uint8_t*)c->sr_map + in_f * sizeof(float), out_f * sizeof(float));
  } else {
    if (write_raw(in_path, in, in_f) != 0) return 1;
    snprintf(cmd, sizeof(cmd), "sr %s %s", in_path, out_path);
    if (ipc_cmd(c, cmd, resp, rn) != 0 || strncmp(resp, "ok", 2) != 0) return 1;
    float* t = NULL;
    if (read_raw(out_path, &t, out_f) != 0) return 1;
    memcpy(out, t, out_f * sizeof(float));
    free(t);
  }
  if (daemon_ms) {
    double v = 0.0;
    if (sscanf(resp + 2, "%lf", &v) == 1) *daemon_ms = v; else *daemon_ms = -1.0;
  }
  return 0;
}

/* Flow: in = 128x64x6 floats, out = 128x64x2 floats, optional static skip */
static int qnn_flow(ipc_t* c, const float* in, size_t in_f, float* out, size_t out_f, double thresh,
                    const char* in_path, const char* out_path, double* daemon_ms, char* resp, size_t rn) {
  char cmd[1200];
  if (c->shm) {
    char shm[700];
    snprintf(shm, sizeof(shm), "%s/cfss_offline_flow.bin", c->dir);
    size_t need = (in_f + out_f) * sizeof(float);
    if (shm_map(&c->fl_map, &c->fl_len, shm, need) != 0) return 1;
    memcpy(c->fl_map, in, in_f * sizeof(float));
    snprintf(cmd, sizeof(cmd), "flow_mem %s", shm);
    if (ipc_cmd(c, cmd, resp, rn) != 0 || strncmp(resp, "ok", 2) != 0) return 1;
    memcpy(out, (const uint8_t*)c->fl_map + in_f * sizeof(float), out_f * sizeof(float));
  } else {
    if (write_raw(in_path, in, in_f) != 0) return 1;
    if (thresh > 0.0) snprintf(cmd, sizeof(cmd), "flow %s %s %g", in_path, out_path, thresh);
    else snprintf(cmd, sizeof(cmd), "flow %s %s", in_path, out_path);
    if (ipc_cmd(c, cmd, resp, rn) != 0 || strncmp(resp, "ok", 2) != 0) return 1;
    float* t = NULL;
    if (read_raw(out_path, &t, out_f) != 0) return 1;
    memcpy(out, t, out_f * sizeof(float));
    free(t);
  }
  if (daemon_ms) {
    double v = 0.0;
    if (sscanf(resp + 2, "%lf", &v) == 1) *daemon_ms = v; else *daemon_ms = -1.0;
  }
  return 0;
}

/* Synthesize a moving test pattern: prev = background + moving square;
 * next is prev shifted by (shift_x, shift_y) pixels. */
static void synth_pair(float* prev, float* next, int w, int h, float shift_x, float shift_y) {
  for (int y = 0; y < h; y++) {
    for (int x = 0; x < w; x++) {
      float fx = (float)x / (float)w;
      float fy = (float)y / (float)h;
      float v = 0.15f + 0.35f * fx + 0.25f * fy;
      for (int c = 0; c < 3; c++) {
        prev[((size_t)y * (size_t)w + x) * 3 + c] = clampf(v * (c == 0 ? 1.0f : (c == 1 ? 0.9f : 0.8f)), 0.0f, 1.0f);
      }
      if (x > w / 4 && x < w / 2 && y > h / 3 && y < h * 2 / 3) {
        prev[((size_t)y * (size_t)w + x) * 3 + 0] = 0.9f;
        prev[((size_t)y * (size_t)w + x) * 3 + 1] = 0.25f;
        prev[((size_t)y * (size_t)w + x) * 3 + 2] = 0.20f;
      }
      if (x > w / 2 + w / 8 && x < w * 3 / 4 + w / 8 && y > h / 2 && y < h * 5 / 6) {
        prev[((size_t)y * (size_t)w + x) * 3 + 0] = 0.20f;
        prev[((size_t)y * (size_t)w + x) * 3 + 1] = 0.85f;
        prev[((size_t)y * (size_t)w + x) * 3 + 2] = 0.85f;
      }
    }
  }
  /* next(x,y) = prev(x - shift_x, y - shift_y) */
  for (int y = 0; y < h; y++) {
    for (int x = 0; x < w; x++) {
      for (int c = 0; c < 3; c++) {
        next[((size_t)y * (size_t)w + x) * 3 + c] =
            sample_bilinear(prev, w, h, (float)x - shift_x, (float)y - shift_y, c);
      }
    }
  }
}

static double g_cfg_skip_threshold = 0.0;

static int legacy_two_frame(ipc_t* ipc, const char* prev_path, const char* next_path, const char* out_prefix, int W, int H, int synth) {
  if (W != 256 || H != 256) {
    fprintf(stderr, "only 256x256 input supported for now (sr model is 256x256)\n");
    return 2;
  }
  size_t frame_floats = (size_t)W * (size_t)H * 3u;
  float* prev = NULL;
  float* next = NULL;
  if (synth) {
    prev = (float*)calloc(frame_floats, sizeof(float));
    next = (float*)calloc(frame_floats, sizeof(float));
    synth_pair(prev, next, W, H, 3.0f, 2.0f);
  } else {
    if (read_raw(prev_path, &prev, frame_floats) != 0) return 1;
    if (read_raw(next_path, &next, frame_floats) != 0) { free(prev); return 1; }
  }

  /* build flow input: 128x256x6 = downscaled prev | next (NHWC) */
  const int FW = 128, FH = 64;   /* round 19: flow grid 128x64 */
  float* low_prev = (float*)calloc((size_t)FW * FH * 3u, sizeof(float));
  float* low_next = (float*)calloc((size_t)FW * FH * 3u, sizeof(float));
  float* flow_in = (float*)calloc((size_t)FW * FH * 6u, sizeof(float));
  float* flow_out = (float*)calloc((size_t)FW * FH * 2u, sizeof(float));
  if (!low_prev || !low_next || !flow_in || !flow_out) return 1;
  resize_bilinear(prev, W, H, low_prev, FW, FH);
  resize_bilinear(next, W, H, low_next, FW, FH);
  for (int y = 0; y < FH; y++) {
    for (int x = 0; x < FW; x++) {
      size_t di = ((size_t)y * FW + x) * 6u;
      size_t si = ((size_t)y * FW + x) * 3u;
      for (int c = 0; c < 3; c++) {
        flow_in[di + c] = low_prev[si + c];
        flow_in[di + 3 + c] = low_next[si + c];
      }
    }
  }
  free(low_prev); free(low_next);

  char flow_in_path[512], flow_out_path[512], mid_path[512], sr_out_path[512];
  snprintf(flow_in_path, sizeof(flow_in_path), "%s.flow_in.raw", out_prefix);
  snprintf(flow_out_path, sizeof(flow_out_path), "%s.flow_out.raw", out_prefix);
  snprintf(mid_path, sizeof(mid_path), "%s.mid.raw", out_prefix);
  snprintf(sr_out_path, sizeof(sr_out_path), "%s.sr.raw", out_prefix);
  if (write_raw(flow_in_path, flow_in, (size_t)FW * FH * 6u) != 0) return 1;

  /* run flow on NPU via daemon */
  char resp[256], flow_resp[256];
  double t_flow0 = now_ms();
  {
    float* fi = flow_in;                    /* still in memory here */
    int rc = qnn_flow(ipc, fi, (size_t)FW * FH * 6u, flow_out, (size_t)FW * FH * 2u,
                      g_cfg_skip_threshold, flow_in_path, flow_out_path, NULL, resp, sizeof(resp));
    if (rc != 0) { fprintf(stderr, "flow request failed: %s\n", resp); return 1; }
  }
  double flow_rtt = now_ms() - t_flow0;
  snprintf(flow_resp, sizeof(flow_resp), "%s", resp);
  free(flow_in);

  /* warp/blend intermediate frame on CPU */
  double t_warp0 = now_ms();
  float* mid = (float*)calloc(frame_floats, sizeof(float));
  if (!mid) return 1;
  float sx_scale = (float)W / (float)FW;  /* 1.0 */
  float sy_scale = (float)H / (float)FH;  /* 2.0 */
  for (int y = 0; y < H; y++) {
    int fy = y * FH / H;
    for (int x = 0; x < W; x++) {
      int fx = x * FW / W;
      size_t fi = ((size_t)fy * FW + (size_t)fx) * 2u;
      float dx = flow_out[fi + 0] * sx_scale;
      float dy = flow_out[fi + 1] * sy_scale;
      /* if flow is garbage/non-finite, fall back to zero motion */
      if (!isfinite(dx) || !isfinite(dy) || fabsf(dx) > 64.0f || fabsf(dy) > 64.0f) {
        dx = 0.0f; dy = 0.0f;
      }
      for (int c = 0; c < 3; c++) {
        float a = sample_bilinear(prev, W, H, (float)x + 0.5f * dx, (float)y + 0.5f * dy, c);
        float b = sample_bilinear(next, W, H, (float)x - 0.5f * dx, (float)y - 0.5f * dy, c);
        mid[((size_t)y * (size_t)W + (size_t)x) * 3u + (size_t)c] = clampf(0.5f * (a + b), 0.0f, 1.0f);
      }
    }
  }
  double warp_ms = now_ms() - t_warp0;

  if (write_raw(mid_path, mid, frame_floats) != 0) return 1;

  /* run SR x2 on the intermediate frame */
  double t_sr0 = now_ms();
  size_t sr_floats = (size_t)(W * 2) * (size_t)(H * 2) * 3u;
  float* sr_out = (float*)malloc(sr_floats * sizeof(float));
  if (!sr_out) return 1;
  if (qnn_sr(ipc, mid, frame_floats, sr_out, sr_floats, mid_path, sr_out_path, NULL, resp, sizeof(resp)) != 0) {
    fprintf(stderr, "sr request failed: %s\n", resp);
    return 1;
  }
  double sr_rtt = now_ms() - t_sr0;

  /* write viewable PPMs */
  char ppm_path[512];
  snprintf(ppm_path, sizeof(ppm_path), "%s_prev.ppm", out_prefix);
  write_ppm(ppm_path, prev, W, H);
  snprintf(ppm_path, sizeof(ppm_path), "%s_mid.ppm", out_prefix);
  write_ppm(ppm_path, mid, W, H);
  snprintf(ppm_path, sizeof(ppm_path), "%s_sr.ppm", out_prefix);
  write_ppm(ppm_path, sr_out, W * 2, H * 2);

  /* basic non-zero checks */
  double sum_flow = 0.0, sum_sr = 0.0;
  for (size_t i = 0; i < (size_t)FW * FH * 2u; i++) sum_flow += fabs((double)flow_out[i]);
  for (size_t i = 0; i < sr_floats; i++) sum_sr += fabs((double)sr_out[i]);

  printf("flow_rtt_ms=%.2f (daemon: %s)\n", flow_rtt, flow_resp);
  printf("warp_ms=%.2f\n", warp_ms);
  printf("sr_rtt_ms=%.2f\n", sr_rtt);
  printf("flow_abs_mean=%.6f sr_abs_mean=%.6f\n", sum_flow / ((double)FW * FH * 2.0), sum_sr / (double)sr_floats);
  printf("outputs: %s_prev.ppm %s_mid.ppm %s_sr.ppm\n", out_prefix, out_prefix, out_prefix);

  free(prev); free(next); free(flow_out); free(mid); free(sr_out);
  return 0;
}

/* ============================ CFTSR-lite: multi-frame temporal SR ========= */
/* For frame N:  flow(N-1 -> N) on HTP  ->  warp TSR_{N-1} (512x512) to N's
 * time  ->  variance/confidence-gated fusion with SR_N  ->  TSR_N.             */

static int clampi(int v, int lo, int hi) { return v < lo ? lo : (v > hi ? hi : v); }

/* single-channel bilinear (for the 1-channel variance map; index y*w+x) */
static float get_px1(const float* img, int w, int h, int x, int y) {
  if (x < 0) x = 0;
  if (x >= w) x = w - 1;
  if (y < 0) y = 0;
  if (y >= h) y = h - 1;
  return img[(size_t)y * (size_t)w + (size_t)x];
}

static float sample_bilinear1(const float* img, int w, int h, float x, float y) {
  float x0 = floorf(x), y0 = floorf(y);
  float fx = x - x0, fy = y - y0;
  int ix = (int)x0, iy = (int)y0;
  float p00 = get_px1(img, w, h, ix, iy);
  float p10 = get_px1(img, w, h, ix + 1, iy);
  float p01 = get_px1(img, w, h, ix, iy + 1);
  float p11 = get_px1(img, w, h, ix + 1, iy + 1);
  float a = p00 * (1.0f - fx) + p10 * fx;
  float b = p01 * (1.0f - fx) + p11 * fx;
  return a * (1.0f - fy) + b * fy;
}

static void sample_bilinear3(const float* img, int w, int h, float x, float y, float out[3]) {
  float x0 = floorf(x), y0 = floorf(y);
  float fx = x - x0, fy = y - y0;
  int ix = (int)x0, iy = (int)y0;
  for (int c = 0; c < 3; c++) {
    float p00 = get_px(img, w, h, ix, iy, c);
    float p10 = get_px(img, w, h, ix + 1, iy, c);
    float p01 = get_px(img, w, h, ix, iy + 1, c);
    float p11 = get_px(img, w, h, ix + 1, iy + 1, c);
    float a = p00 * (1.0f - fx) + p10 * fx;
    float b = p01 * (1.0f - fx) + p11 * fx;
    out[c] = a * (1.0f - fy) + b * fy;
  }
}

/* separable box blur radius r; tmp must be w*h floats */
static void box_blur(const float* src, float* dst, float* tmp, int w, int h, int r) {
  float inv = 1.0f / (float)(2 * r + 1);
  for (int y = 0; y < h; y++) {
    float acc = 0.0f;
    for (int k = -r; k <= r; k++) acc += src[(size_t)y * w + clampi(k, 0, w - 1)];
    for (int x = 0; x < w; x++) {
      tmp[(size_t)y * w + x] = acc * inv;
      int xo = clampi(x - r, 0, w - 1), xi = clampi(x + r + 1, 0, w - 1);
      acc += src[(size_t)y * w + xi] - src[(size_t)y * w + xo];
    }
  }
  for (int x = 0; x < w; x++) {
    float acc = 0.0f;
    for (int k = -r; k <= r; k++) acc += tmp[(size_t)clampi(k, 0, h - 1) * w + x];
    for (int y = 0; y < h; y++) {
      dst[(size_t)y * w + x] = acc * inv;
      int yo = clampi(y - r, 0, h - 1), yi = clampi(y + r + 1, 0, h - 1);
      acc += tmp[(size_t)yi * w + x] - tmp[(size_t)yo * w + x];
    }
  }
}

/* Warp history (w2 x h2, `ch` channels) to the current frame's time with a
 * low-res backward flow (fw x fh, values in mid-res W x H pixels where
 * W = w2/2, H = h2/2). valid[i] = 0 when the source sample falls outside. */
static float g_flow_sx = 0.0f, g_flow_sy = 0.0f;   /* 0 = derive from the frame size */

/* One traversal for both the RGB history and its variance plane: the flow lookup
 * and the coordinate math are shared, which roughly halves warp_ms on the device
 * (the 1-channel pass used to redo all of it). */
static void warp_history_hr2(const float* src3, const float* srcv, int w2, int h2,
                             const float* flow, int fw, int fh,
                             float* dst3, float* dstv, uint8_t* valid) {
  int W = w2 / 2, H = h2 / 2;
  float sx_mid = g_flow_sx > 0.0f ? g_flow_sx : (float)W / (float)fw;
  float sy_mid = g_flow_sy > 0.0f ? g_flow_sy : (float)H / (float)fh;
  for (int y = 0; y < h2; y++) {
    float my = ((float)y + 0.5f) * (float)H / (float)h2 - 0.5f;
    float ly = (my + 0.5f) * (float)fh / (float)H - 0.5f;
    int iy = (int)floorf(ly);
    float ay = ly - (float)iy;
    int iy0 = clampi(iy, 0, fh - 1), iy1 = clampi(iy + 1, 0, fh - 1);
    for (int x = 0; x < w2; x++) {
      float mx = ((float)x + 0.5f) * (float)W / (float)w2 - 0.5f;
      float lx = (mx + 0.5f) * (float)fw / (float)W - 0.5f;
      int ix = (int)floorf(lx);
      float ax = lx - (float)ix;
      int ix0 = clampi(ix, 0, fw - 1), ix1 = clampi(ix + 1, 0, fw - 1);
      const float* q00 = flow + ((size_t)iy0 * fw + ix0) * 2;
      const float* q10 = flow + ((size_t)iy0 * fw + ix1) * 2;
      const float* q01 = flow + ((size_t)iy1 * fw + ix0) * 2;
      const float* q11 = flow + ((size_t)iy1 * fw + ix1) * 2;
      float dxl = (q00[0] * (1 - ax) + q10[0] * ax) * (1 - ay) + (q01[0] * (1 - ax) + q11[0] * ax) * ay;
      float dyl = (q00[1] * (1 - ax) + q10[1] * ax) * (1 - ay) + (q01[1] * (1 - ax) + q11[1] * ax) * ay;
      float dx = dxl * sx_mid, dy = dyl * sy_mid;
      if (!isfinite(dx) || !isfinite(dy) || fabsf(dx) > 64.0f || fabsf(dy) > 64.0f) { dx = 0.0f; dy = 0.0f; }
      float smx = mx - dx, smy = my - dy;
      float sx = (smx + 0.5f) * (float)w2 / (float)W - 0.5f;
      float sy = (smy + 0.5f) * (float)h2 / (float)H - 0.5f;
      size_t i = (size_t)y * (size_t)w2 + (size_t)x;
      if (sx < 0.0f || sy < 0.0f || sx > (float)(w2 - 1) || sy > (float)(h2 - 1)) {
        valid[i] = 0;
        dst3[i * 3] = dst3[i * 3 + 1] = dst3[i * 3 + 2] = 0.0f;
        dstv[i] = 0.0f;
      } else {
        valid[i] = 1;
        sample_bilinear3(src3, w2, h2, sx, sy, &dst3[i * 3]);
        dstv[i] = sample_bilinear1(srcv, w2, h2, sx, sy);
      }
    }
  }
}

static double psnr_rgb(const float* a, const float* b, size_t n_floats) {
  double se = 0.0;
  for (size_t i = 0; i < n_floats; i++) {
    double d = (double)clampf(a[i], 0.0f, 1.0f) - (double)clampf(b[i], 0.0f, 1.0f);
    se += d * d;
  }
  double mse = se / (double)n_floats;
  if (mse < 1e-12) return 99.0;
  return -10.0 * log10(mse);
}

/* read a float32 raw RGB frame of `floats` values; if it looks 0..255, scale to 0..1 */
static int read_frame_auto(const char* path, float** out, size_t floats) {
  if (read_raw(path, out, floats) != 0) return -1;
  float mx = 0.0f;
  for (size_t i = 0; i < floats; i++) if ((*out)[i] > mx) mx = (*out)[i];
  if (mx > 1.5f && mx <= 260.0f) for (size_t i = 0; i < floats; i++) (*out)[i] /= 255.0f;
  return 0;
}

static int cmp_pstr(const void* a, const void* b) {
  return strcmp(*(const char* const*)a, *(const char* const*)b);
}

static int ends_with(const char* s, const char* suf) {
  size_t a = strlen(s), b = strlen(suf);
  return a >= b && !strcmp(s + a - b, suf);
}

static int split_list(char* arg, char** out, int max) {
  int n = 0;
  char* p = arg;
  while (p && *p && n < max) {
    char* c = strchr(p, ',');
    if (c) *c = 0;
    /* trim spaces */
    while (*p == ' ' || *p == '\t') p++;
    char* e = p + strlen(p);
    while (e > p && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\n')) *--e = 0;
    if (*p) out[n++] = p;
    p = c ? c + 1 : NULL;
  }
  return n;
}

static void usage(void) {
  fprintf(stderr,
          "usage:\n"
          "  cfss_offline --ipc <sock> --synth --out prefix [--w 256 --h 256]\n"
          "  cfss_offline --ipc <sock> --prev a.raw --next b.raw --out prefix\n"
          "  cfss_offline --ipc <sock> (--frames a.raw,b.raw,... | --dir frames_dir) --out prefix\n"
          "               [--ref f0_hr.raw,f1_hr.raw,...] [--skip-static <mad>] [--tau <v>] [--alpha-max <v>]\n"
          "               [--shm [--shm-dir dir]] [--flow-scale sx,sy]\n"
          "  --shm         use sr_mem/flow_mem shared memory instead of raw files\n"
          "  --detail <k>  put back k x the SR high frequency after fusion (default 0.5)\n"
          "  --tau <v>     fixed fusion confidence scale (default: adaptive, 1.2 x mean |SR-warped| clamped to [0.010, 0.060])\n"
          "  --dump-flow <path>  append every computed flow field (f32, FW x FH x 2 = 128 x 64 x 2 per frame,\n"
          "                dx then dy, LR pixels, frame order 1..N-1) to <path>; prints per-frame flow stats\n"
          "  --flow-scale  flow units -> LR pixels multiplier (default: W/FW, H/FH = 2,4).\n"
          "                Raise it if warp_resid stays large and psnr_tsr drops below psnr_sr.\n"
          "  --ref         HR ground truth, float32 512x512x3 raw; one per frame (or a single last frame)\n"
          "  --skip-static flow static-skip MAD threshold in 0..1 (0 disables the skip)\n"
          "  multi-frame outputs per frame N: <prefix>_sr_frameN.ppm, <prefix>_tsr_frameN.ppm\n");
}

int main(int argc, char** argv) {
  const char* ipc = NULL;
  int use_shm = 0;
  const char* shm_dir = "/data/local/tmp/cfss_shm";
  const char* prev_path = NULL;
  const char* next_path = NULL;
  const char* out_prefix = NULL;
  const char* frames_arg = NULL;
  const char* dir_arg = NULL;
  const char* ref_arg = NULL;
  int W = 256, H = 256;
  int synth = 0;
  char flow_scale[64] = {0};
  float tau = 0.06f, alpha_max = 0.5f, detail = 0.5f;
  int tau_set = 0;
  const char* dump_flow = NULL;

  for (int i = 1; i < argc; i++) {
    if (!strcmp(argv[i], "--ipc") && i + 1 < argc) ipc = argv[++i];
    else if (!strcmp(argv[i], "--prev") && i + 1 < argc) prev_path = argv[++i];
    else if (!strcmp(argv[i], "--next") && i + 1 < argc) next_path = argv[++i];
    else if (!strcmp(argv[i], "--frames") && i + 1 < argc) frames_arg = argv[++i];
    else if (!strcmp(argv[i], "--dir") && i + 1 < argc) dir_arg = argv[++i];
    else if (!strcmp(argv[i], "--ref") && i + 1 < argc) ref_arg = argv[++i];
    else if (!strcmp(argv[i], "--out") && i + 1 < argc) out_prefix = argv[++i];
    else if (!strcmp(argv[i], "--w") && i + 1 < argc) W = atoi(argv[++i]);
    else if (!strcmp(argv[i], "--h") && i + 1 < argc) H = atoi(argv[++i]);
    else if (!strcmp(argv[i], "--synth")) synth = 1;
    else if (!strcmp(argv[i], "--flow-scale") && i + 1 < argc) snprintf(flow_scale, sizeof(flow_scale), "%s", argv[++i]);
    else if (!strcmp(argv[i], "--shm")) use_shm = 1;
    else if (!strcmp(argv[i], "--shm-dir") && i + 1 < argc) shm_dir = argv[++i];
    else if (!strcmp(argv[i], "--skip-static") && i + 1 < argc) g_cfg_skip_threshold = atof(argv[++i]);
    else if (!strcmp(argv[i], "--tau") && i + 1 < argc) { tau = (float)atof(argv[++i]); tau_set = 1; }
    else if (!strcmp(argv[i], "--dump-flow") && i + 1 < argc) dump_flow = argv[++i];
    else if (!strcmp(argv[i], "--alpha-max") && i + 1 < argc) alpha_max = (float)atof(argv[++i]);
    else if (!strcmp(argv[i], "--detail") && i + 1 < argc) detail = (float)atof(argv[++i]);
    else if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) { usage(); return 0; }
  }
  if (!ipc || !out_prefix) { usage(); return 2; }
  if (flow_scale[0]) {
    float a = 0.0f, b = 0.0f;
    if (sscanf(flow_scale, "%f,%f", &a, &b) == 2 && a > 0.0f && b > 0.0f) { g_flow_sx = a; g_flow_sy = b; }
    else { fprintf(stderr, "--flow-scale expects \"sx,sy\" with both > 0\n"); return 2; }
  }
  ipc_t conn;
  if (ipc_open(&conn, ipc, use_shm, shm_dir) != 0) return 1;
  if (use_shm) printf("ipc: shared memory mode, dir=%s\n", shm_dir);

  /* legacy two-frame (插帧) modes keep their original behaviour */
  if (synth || prev_path || next_path) {
    if (!synth && (!prev_path || !next_path)) { usage(); return 2; }
    int rc = legacy_two_frame(&conn, prev_path, next_path, out_prefix, W, H, synth);
    ipc_close(&conn);
    return rc;
  }
  if (W != 256 || H != 256) {
    fprintf(stderr, "only 256x256 input supported (sr model is 256x256)\n");
    return 2;
  }
  if (!frames_arg && !dir_arg) { usage(); return 2; }

  /* ---- collect frame list ---- */
  char* flist[64];
  int nf = 0;
  char* frames_dup = frames_arg ? strdup(frames_arg) : NULL;
  if (frames_dup) nf = split_list(frames_dup, flist, 64);
  if (nf == 0 && dir_arg) {
    DIR* d = opendir(dir_arg);
    if (!d) { fprintf(stderr, "opendir %s: %s\n", dir_arg, strerror(errno)); return 1; }
    struct dirent* e;
    while ((e = readdir(d)) != NULL && nf < 64) {
      if (e->d_name[0] == '.' || !ends_with(e->d_name, ".raw")) continue;
      if (strstr(e->d_name, ".flow_") || strstr(e->d_name, ".sr_") || strstr(e->d_name, ".mid")) continue;
      char path[1024];
      snprintf(path, sizeof(path), "%s/%s", dir_arg, e->d_name);
      struct stat stt;
      if (stat(path, &stt) != 0 || (size_t)stt.st_size != (size_t)W * H * 3 * sizeof(float)) continue;
      flist[nf] = strdup(path);
      nf++;
    }
    closedir(d);
    if (nf > 1) qsort(flist, nf, sizeof(char*), cmp_pstr);
  }
  if (nf < 2) { fprintf(stderr, "need at least 2 frames (got %d)\n", nf); return 2; }

  char* rlist[64];
  int nr = 0;
  char* ref_dup = ref_arg ? strdup(ref_arg) : NULL;
  if (ref_dup) nr = split_list(ref_dup, rlist, 64);

  const int W2 = W * 2, H2 = H * 2, FW = 128, FH = 64;   /* round 19: flow grid 128x64 */
  const size_t ff = (size_t)W * H * 3u, hf = (size_t)W2 * H2 * 3u, hp = (size_t)W2 * H2;
  float** frames = (float**)calloc((size_t)nf, sizeof(float*));
  for (int i = 0; i < nf; i++) {
    if (read_frame_auto(flist[i], &frames[i], ff) != 0) {
      fprintf(stderr, "cannot read frame %d: %s\n", i, flist[i]);
      return 1;
    }
  }
  printf("frames=%d out=%s tau=%s alpha_max=%.2f detail=%.2f skip_static=%.4f\n", nf, out_prefix,
         tau_set ? "fixed" : "adaptive", alpha_max, detail, g_cfg_skip_threshold);
  if (dump_flow) { FILE* df = fopen(dump_flow, "wb"); if (df) fclose(df); else fprintf(stderr, "warning: cannot write --dump-flow %s\n", dump_flow); }

  float* cur_sr = (float*)malloc(hf * sizeof(float));
  float* tsr = (float*)malloc(hf * sizeof(float));
  float* prev_tsr = (float*)malloc(hf * sizeof(float));
  float* warped = (float*)malloc(hf * sizeof(float));
  float* wvar = (float*)malloc(hp * sizeof(float));
  float* var_prev = (float*)malloc(hp * sizeof(float));
  float* var_cur = (float*)malloc(hp * sizeof(float));
  float* dmap = (float*)malloc(hp * sizeof(float));
  float* dloc = (float*)malloc(hp * sizeof(float));
  float* btmp = (float*)malloc(hp * sizeof(float));
  uint8_t* valid = (uint8_t*)malloc(hp);
  float* flow = (float*)malloc((size_t)FW * FH * 2u * sizeof(float));
  float* flow_in = (float*)malloc((size_t)FW * FH * 6u * sizeof(float));
  float* low_prev = (float*)malloc((size_t)FW * FH * 3u * sizeof(float));
  float* low_next = (float*)malloc((size_t)FW * FH * 3u * sizeof(float));
  float* ref_bi = (float*)malloc(hf * sizeof(float));
  float* pl1 = (float*)malloc(hp * sizeof(float));
  float* pl2 = (float*)malloc(hp * sizeof(float));
  float* pl3 = (float*)malloc(hp * sizeof(float));
  if (!cur_sr || !tsr || !prev_tsr || !warped || !wvar || !var_prev || !var_cur || !dmap || !dloc ||
      !btmp || !valid || !flow || !flow_in || !low_prev || !low_next || !ref_bi || !pl1 || !pl2 || !pl3) {
    fprintf(stderr, "out of memory\n");
    return 1;
  }
  char flow_in_path[600], flow_out_path[600], sr_in_path[600], sr_out_path[600];
  snprintf(flow_in_path, sizeof(flow_in_path), "%s.tmp_flow_in.raw", out_prefix);
  snprintf(flow_out_path, sizeof(flow_out_path), "%s.tmp_flow_out.raw", out_prefix);
  snprintf(sr_in_path, sizeof(sr_in_path), "%s.tmp_sr_in.raw", out_prefix);
  snprintf(sr_out_path, sizeof(sr_out_path), "%s.tmp_sr_out.raw", out_prefix);

  double sum_flow = 0, sum_warp = 0, sum_sr = 0, sum_fuse = 0;
  double sum_gain_bi = 0, sum_gain_ref = 0;
  int n_gain_bi = 0, n_gain_ref = 0;

  for (int n = 0; n < nf; n++) {
    const float* cur = frames[n];
    double flow_ms = 0.0, warp_ms = 0.0, sr_ms = 0.0, fuse_ms = 0.0, warp_resid = 0.0;
    char resp[256] = {0};

    /* --- SR of current frame on NPU --- */
    double t0 = now_ms();
    double daemon_ms = 0.0;
    if (qnn_sr(&conn, cur, ff, cur_sr, hf, sr_in_path, sr_out_path, &daemon_ms, resp, sizeof(resp)) != 0) {
      fprintf(stderr, "sr request failed: %s\n", resp);
      return 1;
    }
    double sr_rtt = now_ms() - t0;
    sr_ms = daemon_ms >= 0.0 ? daemon_ms : sr_rtt;

    if (n == 0) {
      memcpy(tsr, cur_sr, hf * sizeof(float));
      for (size_t i = 0; i < hp; i++) var_cur[i] = 0.0f;
    } else {
      /* --- flow (N-1 -> N) on NPU --- */
      resize_bilinear(frames[n - 1], W, H, low_prev, FW, FH);
      resize_bilinear(cur, W, H, low_next, FW, FH);
      for (int y = 0; y < FH; y++) {
        for (int x = 0; x < FW; x++) {
          size_t di = ((size_t)y * FW + x) * 6u, si = ((size_t)y * FW + x) * 3u;
          for (int c = 0; c < 3; c++) { flow_in[di + c] = low_prev[si + c]; flow_in[di + 3 + c] = low_next[si + c]; }
        }
      }
      double tf = now_ms();
      if (qnn_flow(&conn, flow_in, (size_t)FW * FH * 6u, flow, (size_t)FW * FH * 2u,
                   g_cfg_skip_threshold, flow_in_path, flow_out_path, NULL, resp, sizeof(resp)) != 0) {
        fprintf(stderr, "flow request failed: %s\n", resp);
        return 1;
      }
      flow_ms = now_ms() - tf;
      if (dump_flow) {
        FILE* df = fopen(dump_flow, "ab");
        if (df) { fwrite(flow, sizeof(float), (size_t)FW * FH * 2u, df); fclose(df); }
        double sx_ = 0, sy_ = 0; float dxmn = 1e9f, dxmx = -1e9f, dymn = 1e9f, dymx = -1e9f; int big = 0;
        for (int i = 0; i < FW * FH; i++) {
          float a = flow[i * 2], b = flow[i * 2 + 1];
          sx_ += a; sy_ += b;
          if (a < dxmn) dxmn = a; if (a > dxmx) dxmx = a;
          if (b < dymn) dymn = b; if (b > dymx) dymx = b;
          if (fabsf(a) > 0.5f || fabsf(b) > 0.5f) big++;
        }
        printf("flow %d: dx mean=%.4f min=%.3f max=%.3f | dy mean=%.4f min=%.3f max=%.3f | |v|>0.5: %.1f%%\n",
               n, sx_ / (FW * FH), dxmn, dxmx, sy_ / (FW * FH), dymn, dymx, 100.0 * big / (FW * FH));
      }

      /* --- warp previous TSR + its variance map to current time --- */
      double tw = now_ms();
      warp_history_hr2(prev_tsr, var_prev, W2, H2, flow, FW, FH, warped, wvar, valid);
      warp_ms = now_ms() - tw;

      /* alignment check: how far the warped history is from this frame's SR */
      double resid = 0.0;
      size_t nres = 0;
      for (size_t i = 0; i < hp; i++) {
        if (!valid[i]) continue;
        for (int c = 0; c < 3; c++) resid += fabs((double)cur_sr[i * 3 + c] - (double)warped[i * 3 + c]);
        nres++;
      }
      warp_resid = nres ? resid / (double)(nres * 3u) : 0.0;

      /* --- confidence-gated fusion --- */
      double tfu = now_ms();
      for (size_t i = 0; i < hp; i++) {
        if (!valid[i]) { dmap[i] = 1.0f; continue; }
        float d = 0.0f;
        for (int c = 0; c < 3; c++) d += fabsf(cur_sr[i * 3 + c] - warped[i * 3 + c]);
        dmap[i] = d * (1.0f / 3.0f);
      }
      box_blur(dmap, dloc, btmp, W2, H2, 2);   /* 5x5 local mean absolute difference */
      /* confidence scale: either the fixed --tau, or adaptive = 1.2 x the mean
       * |SR - warped| of this frame (clamped to [0.010, 0.060]).  Adaptive keeps
       * the gate meaningful for both a weak (bilinear) and a strong CNN SR:
       * a pixel is trusted only when it disagrees clearly less than average. */
      float tau_eff = tau;
      if (!tau_set) {
        double sdm = 0.0; size_t ndm = 0;
        for (size_t i = 0; i < hp; i++) if (valid[i]) { sdm += dmap[i]; ndm++; }
        float dmean = ndm ? (float)(sdm / (double)ndm) : 0.0f;
        tau_eff = 1.2f * dmean;
        if (tau_eff < 0.010f) tau_eff = 0.010f;
        if (tau_eff > 0.060f) tau_eff = 0.060f;
      }
      for (size_t i = 0; i < hp; i++) {
        float w = 0.0f;
        if (valid[i]) {
          float r = dloc[i] / tau_eff;
          float conf = 1.0f / (1.0f + r * r);           /* low difference -> trust history */
          float vr = wvar[i] / (tau_eff * tau_eff);
          conf *= 1.0f / (1.0f + 0.5f * vr);            /* penalise high accumulated variance */
          w = alpha_max * conf;
        }
        double se = 0.0;
        for (int c = 0; c < 3; c++) {
          float v = clampf(w * warped[i * 3 + c] + (1.0f - w) * cur_sr[i * 3 + c], 0.0f, 1.0f);
          tsr[i * 3 + c] = v;
          float e = cur_sr[i * 3 + c] - v;
          se += (double)e * (double)e;
        }
        /* running variance: decayed warped variance + innovation energy */
        var_cur[i] = 0.85f * wvar[i] + (0.15f / 3.0f) * (float)se;
      }
      /* detail re-injection: recursive fusion low-passes the image a little on
       * every frame, so put back the high frequency of this frame's SR.
       * tsr += detail * (SR - blur5(SR)) */
      if (detail > 0.0f) {
        for (int c = 0; c < 3; c++) {
          for (size_t i = 0; i < hp; i++) pl1[i] = cur_sr[i * 3 + c];
          box_blur(pl1, pl2, pl3, W2, H2, 2);
          for (size_t i = 0; i < hp; i++) {
            float hfreq = pl1[i] - pl2[i];
            tsr[i * 3 + c] = clampf(tsr[i * 3 + c] + detail * hfreq, 0.0f, 1.0f);
          }
        }
      }
      fuse_ms = now_ms() - tfu;
    }

    /* --- PSNR (vs HR ref if provided, else vs bilinear 2x of the input) --- */
    double psnr_sr = -1.0, psnr_tsr = -1.0;
    const char* rk = "bilinear";
    float* ref = NULL;
    if (nr > 0) {
      const char* rp = NULL;
      if (nr == nf) rp = rlist[n];
      else if (n == nf - 1) rp = rlist[0];
      if (rp) {
        if (read_frame_auto(rp, &ref, hf) == 0) rk = "ref";
        else { fprintf(stderr, "warning: cannot read ref %s, falling back to bilinear\n", rp); ref = NULL; }
      }
    }
    if (!ref) {
      resize_bilinear(cur, W, H, ref_bi, W2, H2);
      ref = ref_bi;
    }
    psnr_sr = psnr_rgb(cur_sr, ref, hf);
    psnr_tsr = psnr_rgb(tsr, ref, hf);
    if (ref != ref_bi) free(ref);
    if (!strcmp(rk, "ref")) { sum_gain_ref += psnr_tsr - psnr_sr; n_gain_ref++; }
    else { sum_gain_bi += psnr_tsr - psnr_sr; n_gain_bi++; }

    /* --- write PPMs --- */
    char pp[600];
    snprintf(pp, sizeof(pp), "%s_sr_frame%d.ppm", out_prefix, n);
    write_ppm(pp, cur_sr, W2, H2);
    snprintf(pp, sizeof(pp), "%s_tsr_frame%d.ppm", out_prefix, n);
    write_ppm(pp, tsr, W2, H2);

    printf("frame %d: flow_ms=%.2f warp_ms=%.2f sr_ms=%.2f fuse_ms=%.2f sr_rtt_ms=%.2f psnr_sr=%.3f psnr_tsr=%.3f warp_resid=%.5f (%s)\n",
           n, flow_ms, warp_ms, sr_ms, fuse_ms, sr_rtt, psnr_sr, psnr_tsr, warp_resid, rk);
    sum_flow += flow_ms; sum_warp += warp_ms; sum_sr += sr_ms; sum_fuse += fuse_ms;

    /* rotate buffers: current becomes previous */
    memcpy(prev_tsr, tsr, hf * sizeof(float));
    memcpy(var_prev, var_cur, hp * sizeof(float));
  }

  printf("summary: frames=%d sr_ms_avg=%.2f flow_ms_avg=%.2f warp_ms_avg=%.2f fuse_ms_avg=%.2f",
         nf, sum_sr / nf, nf > 1 ? sum_flow / (nf - 1) : 0.0, nf > 1 ? sum_warp / (nf - 1) : 0.0,
         nf > 1 ? sum_fuse / (nf - 1) : 0.0);
  if (n_gain_ref) printf(" psnr_gain_ref_avg=%.3f dB", sum_gain_ref / n_gain_ref);
  else printf(" psnr_gain_ref_avg=n/a (no --ref given)");
  if (n_gain_bi) printf(" psnr_gain_vs_bilinear(hint only)=%.3f dB", sum_gain_bi / n_gain_bi);
  printf("\noutputs: %s_sr_frame0..%d.ppm %s_tsr_frame0..%d.ppm\n", out_prefix, nf - 1, out_prefix, nf - 1);

  if (!use_shm) { unlink(flow_in_path); unlink(flow_out_path); unlink(sr_in_path); unlink(sr_out_path); }
  ipc_close(&conn);
  for (int i = 0; i < nf; i++) free(frames[i]);
  free(frames);
  free(frames_dup); free(ref_dup);
  free(cur_sr); free(tsr); free(prev_tsr); free(warped); free(wvar); free(var_prev); free(var_cur);
  free(dmap); free(dloc); free(btmp); free(valid); free(flow); free(flow_in); free(low_prev); free(low_next);
  free(ref_bi); free(pl1); free(pl2); free(pl3);
  return 0;
}
