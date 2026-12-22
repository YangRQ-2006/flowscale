/*
 * cfss_offline - offline frame-generation / super-resolution pipeline test.
 *
 * Reads two 256x256x3 float32 RGB frames (or generates a synthetic pair),
 * asks the qnn_runner daemon for optical flow (128x256x2), warps/blends an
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
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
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

static int send_cmd(const char* ipc, const char* cmd, char* resp, size_t resp_size) {
  int c = socket(AF_UNIX, SOCK_STREAM, 0);
  if (c < 0) return -1;
  struct sockaddr_un addr;
  memset(&addr, 0, sizeof(addr));
  addr.sun_family = AF_UNIX;
  if (strlen(ipc) >= sizeof(addr.sun_path)) { close(c); return -1; }
  snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", ipc);
  if (connect(c, (struct sockaddr*)&addr, sizeof(addr)) != 0) {
    fprintf(stderr, "connect %s: %s\n", ipc, strerror(errno));
    close(c);
    return -1;
  }
  send(c, cmd, strlen(cmd), 0);
  ssize_t r = recv(c, resp, resp_size - 1, 0);
  close(c);
  if (r <= 0) return -1;
  resp[r] = 0;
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

int main(int argc, char** argv) {
  const char* ipc = NULL;
  const char* prev_path = NULL;
  const char* next_path = NULL;
  const char* out_prefix = NULL;
  int W = 256, H = 256;
  int synth = 0;

  for (int i = 1; i < argc; i++) {
    if (!strcmp(argv[i], "--ipc") && i + 1 < argc) ipc = argv[++i];
    else if (!strcmp(argv[i], "--prev") && i + 1 < argc) prev_path = argv[++i];
    else if (!strcmp(argv[i], "--next") && i + 1 < argc) next_path = argv[++i];
    else if (!strcmp(argv[i], "--out") && i + 1 < argc) out_prefix = argv[++i];
    else if (!strcmp(argv[i], "--w") && i + 1 < argc) W = atoi(argv[++i]);
    else if (!strcmp(argv[i], "--h") && i + 1 < argc) H = atoi(argv[++i]);
    else if (!strcmp(argv[i], "--synth")) synth = 1;
    else if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) {
      fprintf(stderr, "usage: %s --ipc <sock> (--synth | --prev a.raw --next b.raw) --out prefix [--w 256 --h 256]\n", argv[0]);
      return 0;
    }
  }
  if (!ipc || !out_prefix || (!synth && (!prev_path || !next_path))) {
    fprintf(stderr, "missing args; use --help\n");
    return 2;
  }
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
  const int FW = 256, FH = 128;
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
  free(flow_in);

  /* run flow on NPU via daemon */
  char cmd[1024], resp[256];
  double t_flow0 = now_ms();
  snprintf(cmd, sizeof(cmd), "flow %s %s", flow_in_path, flow_out_path);
  if (send_cmd(ipc, cmd, resp, sizeof(resp)) != 0 || strncmp(resp, "ok", 2) != 0) {
    fprintf(stderr, "flow request failed: %s\n", resp);
    return 1;
  }
  double flow_rtt = now_ms() - t_flow0;
  if (read_raw(flow_out_path, &flow_out, (size_t)FW * FH * 2u) != 0) return 1;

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
  snprintf(cmd, sizeof(cmd), "sr %s %s", mid_path, sr_out_path);
  if (send_cmd(ipc, cmd, resp, sizeof(resp)) != 0 || strncmp(resp, "ok", 2) != 0) {
    fprintf(stderr, "sr request failed: %s\n", resp);
    return 1;
  }
  double sr_rtt = now_ms() - t_sr0;
  size_t sr_floats = (size_t)(W * 2) * (size_t)(H * 2) * 3u;
  float* sr_out = NULL;
  if (read_raw(sr_out_path, &sr_out, sr_floats) != 0) return 1;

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

  printf("flow_rtt_ms=%.2f (daemon npu: %s)\n", flow_rtt, resp);
  printf("warp_ms=%.2f\n", warp_ms);
  printf("sr_rtt_ms=%.2f\n", sr_rtt);
  printf("flow_abs_mean=%.6f sr_abs_mean=%.6f\n", sum_flow / ((double)FW * FH * 2.0), sum_sr / (double)sr_floats);
  printf("outputs: %s_prev.ppm %s_mid.ppm %s_sr.ppm\n", out_prefix, out_prefix, out_prefix);

  free(prev); free(next); free(flow_out); free(mid); free(sr_out);
  return 0;
}
