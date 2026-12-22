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

static double g_cfg_skip_threshold = 0.0;

static int legacy_two_frame(const char* ipc, const char* prev_path, const char* next_path, const char* out_prefix, int W, int H, int synth) {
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
  char cmd[1024], resp[256], flow_resp[160];
  double t_flow0 = now_ms();
  snprintf(cmd, sizeof(cmd), "flow %s %s %g", flow_in_path, flow_out_path, g_cfg_skip_threshold);
  if (g_cfg_skip_threshold <= 0.0) snprintf(cmd, sizeof(cmd), "flow %s %s", flow_in_path, flow_out_path);
  if (send_cmd(ipc, cmd, resp, sizeof(resp)) != 0 || strncmp(resp, "ok", 2) != 0) {
    fprintf(stderr, "flow request failed: %s\n", resp);
    return 1;
  }
  double flow_rtt = now_ms() - t_flow0;
  snprintf(flow_resp, sizeof(flow_resp), "%s", resp);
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
static void warp_history_hr(const float* src, int ch, int w2, int h2,
                            const float* flow, int fw, int fh,
                            float* dst, uint8_t* valid) {
  int W = w2 / 2, H = h2 / 2;
  float sx_mid = (float)W / (float)fw, sy_mid = (float)H / (float)fh;
  for (int y = 0; y < h2; y++) {
    float my = ((float)y + 0.5f) * (float)H / (float)h2 - 0.5f;
    for (int x = 0; x < w2; x++) {
      float mx = ((float)x + 0.5f) * (float)W / (float)w2 - 0.5f;
      float lx = (mx + 0.5f) * (float)fw / (float)W - 0.5f;
      float ly = (my + 0.5f) * (float)fh / (float)H - 0.5f;
      int ix = (int)floorf(lx), iy = (int)floorf(ly);
      float ax = lx - (float)ix, ay = ly - (float)iy;
      int ix0 = clampi(ix, 0, fw - 1), ix1 = clampi(ix + 1, 0, fw - 1);
      int iy0 = clampi(iy, 0, fh - 1), iy1 = clampi(iy + 1, 0, fh - 1);
      float* q;
      q = &((float*)flow)[((size_t)iy0 * fw + ix0) * 2];
      float f00x = q[0], f00y = q[1];
      q = &((float*)flow)[((size_t)iy0 * fw + ix1) * 2];
      float f10x = q[0], f10y = q[1];
      q = &((float*)flow)[((size_t)iy1 * fw + ix0) * 2];
      float f01x = q[0], f01y = q[1];
      q = &((float*)flow)[((size_t)iy1 * fw + ix1) * 2];
      float f11x = q[0], f11y = q[1];
      float dxl = (f00x * (1 - ax) + f10x * ax) * (1 - ay) + (f01x * (1 - ax) + f11x * ax) * ay;
      float dyl = (f00y * (1 - ax) + f10y * ax) * (1 - ay) + (f01y * (1 - ax) + f11y * ax) * ay;
      float dx = dxl * sx_mid, dy = dyl * sy_mid;
      if (!isfinite(dx) || !isfinite(dy) || fabsf(dx) > 64.0f || fabsf(dy) > 64.0f) { dx = 0.0f; dy = 0.0f; }
      float smx = mx - dx, smy = my - dy;
      float sx = (smx + 0.5f) * (float)w2 / (float)W - 0.5f;
      float sy = (smy + 0.5f) * (float)h2 / (float)H - 0.5f;
      size_t i = (size_t)y * (size_t)w2 + (size_t)x;
      if (sx < 0.0f || sy < 0.0f || sx > (float)(w2 - 1) || sy > (float)(h2 - 1)) {
        valid[i] = 0;
        for (int c = 0; c < ch; c++) dst[i * (size_t)ch + c] = 0.0f;
      } else {
        valid[i] = 1;
        if (ch == 3) {
          sample_bilinear3(src, w2, h2, sx, sy, &dst[i * 3]);
        } else {
          dst[i] = sample_bilinear1(src, w2, h2, sx, sy);
        }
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
          "  multi-frame outputs per frame N: <prefix>_sr_frameN.ppm, <prefix>_tsr_frameN.ppm\n");
}

int main(int argc, char** argv) {
  const char* ipc = NULL;
  const char* prev_path = NULL;
  const char* next_path = NULL;
  const char* out_prefix = NULL;
  const char* frames_arg = NULL;
  const char* dir_arg = NULL;
  const char* ref_arg = NULL;
  int W = 256, H = 256;
  int synth = 0;
  float tau = 0.06f, alpha_max = 0.75f;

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
    else if (!strcmp(argv[i], "--skip-static") && i + 1 < argc) g_cfg_skip_threshold = atof(argv[++i]);
    else if (!strcmp(argv[i], "--tau") && i + 1 < argc) tau = (float)atof(argv[++i]);
    else if (!strcmp(argv[i], "--alpha-max") && i + 1 < argc) alpha_max = (float)atof(argv[++i]);
    else if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) { usage(); return 0; }
  }
  if (!ipc || !out_prefix) { usage(); return 2; }

  /* legacy two-frame (插帧) modes keep their original behaviour */
  if (synth || prev_path || next_path) {
    if (!synth && (!prev_path || !next_path)) { usage(); return 2; }
    return legacy_two_frame(ipc, prev_path, next_path, out_prefix, W, H, synth);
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

  const int W2 = W * 2, H2 = H * 2, FW = 256, FH = 128;
  const size_t ff = (size_t)W * H * 3u, hf = (size_t)W2 * H2 * 3u, hp = (size_t)W2 * H2;
  float** frames = (float**)calloc((size_t)nf, sizeof(float*));
  for (int i = 0; i < nf; i++) {
    if (read_frame_auto(flist[i], &frames[i], ff) != 0) {
      fprintf(stderr, "cannot read frame %d: %s\n", i, flist[i]);
      return 1;
    }
  }
  printf("frames=%d out=%s tau=%.4f alpha_max=%.2f skip_static=%.4f\n", nf, out_prefix, tau, alpha_max,
         g_cfg_skip_threshold);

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
  if (!cur_sr || !tsr || !prev_tsr || !warped || !wvar || !var_prev || !var_cur || !dmap || !dloc ||
      !btmp || !valid || !flow || !flow_in || !low_prev || !low_next || !ref_bi) {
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
    double flow_ms = 0.0, warp_ms = 0.0, sr_ms = 0.0, fuse_ms = 0.0;
    char resp[256] = {0};

    /* --- SR of current frame on NPU --- */
    if (write_raw(sr_in_path, cur, ff) != 0) return 1;
    char cmd[1024];
    snprintf(cmd, sizeof(cmd), "sr %s %s", sr_in_path, sr_out_path);
    double t0 = now_ms();
    if (send_cmd(ipc, cmd, resp, sizeof(resp)) != 0 || strncmp(resp, "ok", 2) != 0) {
      fprintf(stderr, "sr request failed: %s\n", resp);
      return 1;
    }
    double sr_rtt = now_ms() - t0;
    double daemon_ms = 0.0;
    if (sscanf(resp + 2, "%lf", &daemon_ms) == 1) sr_ms = daemon_ms; else sr_ms = sr_rtt;
    float* sr_tmp = NULL;
    if (read_raw(sr_out_path, &sr_tmp, hf) != 0) return 1;
    memcpy(cur_sr, sr_tmp, hf * sizeof(float));
    free(sr_tmp);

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
      if (write_raw(flow_in_path, flow_in, (size_t)FW * FH * 6u) != 0) return 1;
      if (g_cfg_skip_threshold > 0.0)
        snprintf(cmd, sizeof(cmd), "flow %s %s %g", flow_in_path, flow_out_path, g_cfg_skip_threshold);
      else
        snprintf(cmd, sizeof(cmd), "flow %s %s", flow_in_path, flow_out_path);
      double tf = now_ms();
      if (send_cmd(ipc, cmd, resp, sizeof(resp)) != 0 || strncmp(resp, "ok", 2) != 0) {
        fprintf(stderr, "flow request failed: %s\n", resp);
        return 1;
      }
      flow_ms = now_ms() - tf;
      float* fl_tmp = NULL;
      if (read_raw(flow_out_path, &fl_tmp, (size_t)FW * FH * 2u) != 0) return 1;
      memcpy(flow, fl_tmp, (size_t)FW * FH * 2u * sizeof(float));
      free(fl_tmp);

      /* --- warp previous TSR + its variance map to current time --- */
      double tw = now_ms();
      warp_history_hr(prev_tsr, 3, W2, H2, flow, FW, FH, warped, valid);
      warp_history_hr(var_prev, 1, W2, H2, flow, FW, FH, wvar, valid);
      warp_ms = now_ms() - tw;

      /* --- confidence-gated fusion --- */
      double tfu = now_ms();
      for (size_t i = 0; i < hp; i++) {
        if (!valid[i]) { dmap[i] = 1.0f; continue; }
        float d = 0.0f;
        for (int c = 0; c < 3; c++) d += fabsf(cur_sr[i * 3 + c] - warped[i * 3 + c]);
        dmap[i] = d * (1.0f / 3.0f);
      }
      box_blur(dmap, dloc, btmp, W2, H2, 2);   /* 5x5 local mean absolute difference */
      for (size_t i = 0; i < hp; i++) {
        float w = 0.0f;
        if (valid[i]) {
          float r = dloc[i] / tau;
          float conf = 1.0f / (1.0f + r * r);           /* low difference -> trust history */
          float vr = wvar[i] / (tau * tau);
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

    printf("frame %d: flow_ms=%.2f warp_ms=%.2f sr_ms=%.2f fuse_ms=%.2f sr_rtt_ms=%.2f psnr_sr=%.3f psnr_tsr=%.3f (%s)\n",
           n, flow_ms, warp_ms, sr_ms, fuse_ms, sr_rtt, psnr_sr, psnr_tsr, rk);
    sum_flow += flow_ms; sum_warp += warp_ms; sum_sr += sr_ms; sum_fuse += fuse_ms;

    /* rotate buffers: current becomes previous */
    memcpy(prev_tsr, tsr, hf * sizeof(float));
    memcpy(var_prev, var_cur, hp * sizeof(float));
  }

  printf("summary: frames=%d sr_ms_avg=%.2f flow_ms_avg=%.2f warp_ms_avg=%.2f fuse_ms_avg=%.2f",
         nf, sum_sr / nf, nf > 1 ? sum_flow / (nf - 1) : 0.0, nf > 1 ? sum_warp / (nf - 1) : 0.0,
         nf > 1 ? sum_fuse / (nf - 1) : 0.0);
  if (n_gain_ref) printf(" psnr_gain_ref_avg=%.3f dB", sum_gain_ref / n_gain_ref);
  if (n_gain_bi) printf(" psnr_gain_vs_bilinear_avg=%.3f dB", sum_gain_bi / n_gain_bi);
  printf("\noutputs: %s_sr_frame0..%d.ppm %s_tsr_frame0..%d.ppm\n", out_prefix, nf - 1, out_prefix, nf - 1);

  unlink(flow_in_path); unlink(flow_out_path); unlink(sr_in_path); unlink(sr_out_path);
  for (int i = 0; i < nf; i++) free(frames[i]);
  free(frames);
  free(frames_dup); free(ref_dup);
  free(cur_sr); free(tsr); free(prev_tsr); free(warped); free(wvar); free(var_prev); free(var_cur);
  free(dmap); free(dloc); free(btmp); free(valid); free(flow); free(flow_in); free(low_prev); free(low_next);
  free(ref_bi);
  return 0;
}
