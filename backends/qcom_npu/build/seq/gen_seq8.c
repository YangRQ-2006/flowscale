/* gen_seq8 — deterministic 8-frame translation sequence for temporal-SR tests.
 *
 * Every frame is a *sample of the same analytic image* shifted by (2,2) HR pixels
 * (= 1 LR pixel) per frame, so the motion is exact and the HR truth is exact:
 *
 *   hr_i(x,y) = img(x - 2i, y - 2i)
 *   lr_i(X,Y) = mean of hr_i over the 2x2 HR block at (2X, 2Y)
 *
 * A static "HUD" patch is drawn on top of every frame *without* shifting, so the
 * sequence also exercises the static-region path (history should win there).
 *
 * Output: <dir>/lr_frame0..7.raw (256x256x3 float32), <dir>/hr_frame0..7.raw
 *         (512x512x3 float32). All values are in [0,1], row 0 = top row.
 *
 * usage: gen_seq8 <out_dir> [frames] [lr_w] [lr_h]
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

static float clampf(float v, float lo, float hi) { return v < lo ? lo : (v > hi ? hi : v); }

/* analytic HR scene: smooth gradients + rings + checker + fine detail */
static void scene(float x, float y, float out[3]) {
  float r = sqrtf((x - 256.0f) * (x - 256.0f) + (y - 256.0f) * (y - 256.0f));
  float base = 0.18f + 0.42f * (x / 512.0f) + 0.18f * (y / 512.0f);
  float rings = 0.16f * sinf(r * 0.22f);
  float chk = ((int)(x / 16.0f) + (int)(y / 16.0f)) & 1 ? 0.045f : -0.045f;
  float fine = 0.05f * sinf(x * 0.9f) * cosf(y * 0.7f);
  float edge = 0.35f * expf(-fabsf(x - 0.5f * y - 120.0f) * 0.09f);
  out[0] = clampf(base + rings + chk + fine + edge, 0.0f, 1.0f);
  out[1] = clampf(base * 0.92f + 0.8f * rings - chk + fine + 0.6f * edge, 0.0f, 1.0f);
  out[2] = clampf(base * 0.85f + 0.5f * rings + 0.6f * chk - fine + 0.3f * edge, 0.0f, 1.0f);
}

/* static overlay patch (does not move between frames) */
static int in_hud(int x, int y) {
  return (x >= 24 && x < 140 && y >= 400 && y < 448);
}

static void apply_hud(float* px, int W, int H) {
  for (int y = 400; y < 448 && y < H; y++)
    for (int x = 24; x < 140 && x < W; x++) {
      int cell = ((x - 24) / 12 + (y - 400) / 12) & 1;
      float v = cell ? 0.92f : 0.06f;
      size_t i = ((size_t)y * (size_t)W + (size_t)x) * 3u;
      px[i + 0] = v;
      px[i + 1] = cell ? 0.88f : 0.10f;
      px[i + 2] = cell ? 0.30f : 0.18f;
    }
}

/* deterministic pseudo-random noise (independent per frame/pixel/channel) */
static float hash01(unsigned k) {
  unsigned x = k * 1664525u + 1013904223u;
  x ^= x >> 13; x *= 2654435761u; x ^= x >> 16;
  return (float)(x & 0xffffffu) / 16777215.0f;
}

/* amplitude: standard deviation of the added sensor-like noise */
static float g_noise = 0.012f;

static int write_raw(const char* path, const float* buf, size_t n) {
  FILE* f = fopen(path, "wb");
  if (!f) { fprintf(stderr, "cannot write %s\n", path); return -1; }
  size_t w = fwrite(buf, sizeof(float), n, f);
  fclose(f);
  return w == n ? 0 : -1;
}

int main(int argc, char** argv) {
  if (argc < 2) {
    fprintf(stderr, "usage: %s <out_dir> [frames=8] [lr_w=256] [lr_h=256]\n", argv[0]);
    return 2;
  }
  const char* dir = argv[1];
  if (getenv("GEN_NOISE")) g_noise = (float)atof(getenv("GEN_NOISE"));
  int nf = argc > 2 ? atoi(argv[2]) : 8;
  int LW = argc > 3 ? atoi(argv[3]) : 256;
  int LH = argc > 4 ? atoi(argv[4]) : 256;
  if (nf < 2 || nf > 32 || LW < 32 || LH < 32) { fprintf(stderr, "bad args\n"); return 2; }
  const int HW = LW * 2, HH = LH * 2;
  mkdir(dir, 0775);

  float* lr = (float*)malloc((size_t)LW * LH * 3u * sizeof(float));
  float* hr = (float*)malloc((size_t)HW * HH * 3u * sizeof(float));
  if (!lr || !hr) return 1;

  int k_frame = 0;
  for (int k = 0; k < nf; k++) {
    k_frame = k;
    float ox = -2.0f * (float)k, oy = -2.0f * (float)k;
    for (int y = 0; y < HH; y++)
      for (int x = 0; x < HW; x++) {
        float c[3];
        scene((float)x + ox, (float)y + oy, c);
        size_t i = ((size_t)y * (size_t)HW + (size_t)x) * 3u;
        hr[i] = c[0]; hr[i + 1] = c[1]; hr[i + 2] = c[2];
      }
    apply_hud(hr, HW, HH);
    for (int Y = 0; Y < LH; Y++)
      for (int X = 0; X < LW; X++)
        for (int c = 0; c < 3; c++) {
          float acc = 0.0f;
          for (int dy = 0; dy < 2; dy++)
            for (int dx = 0; dx < 2; dx++) {
              size_t j = (((size_t)(Y * 2 + dy)) * (size_t)HW + (size_t)(X * 2 + dx)) * 3u + (size_t)c;
              acc += hr[j];
            }
          unsigned k = ((unsigned)k_frame * 2654435761u) ^ ((unsigned)(Y * LW + X) * 2246822519u) ^ (unsigned)c;
          float n = (hash01(k) + hash01(k ^ 0x9e3779b9u)) - 1.0f;   /* ~N(0, .41) */
          lr[((size_t)Y * (size_t)LW + (size_t)X) * 3u + (size_t)c] =
              clampf(acc * 0.25f + n * g_noise * 1.732f, 0.0f, 1.0f);
        }
    char p[1200];
    snprintf(p, sizeof(p), "%s/lr_frame%d.raw", dir, k);
    if (write_raw(p, lr, (size_t)LW * LH * 3u) != 0) return 1;
    snprintf(p, sizeof(p), "%s/hr_frame%d.raw", dir, k);
    if (write_raw(p, hr, (size_t)HW * HH * 3u) != 0) return 1;
    printf("frame %d: shift=(-%d,-%d) HR %dx%d -> lr_frame%d.raw / hr_frame%d.raw\n",
           k, 2 * k, 2 * k, HW, HH, k, k);
  }
  printf("done: %d frames in %s (LR %dx%d x3 f32, HR %dx%d x3 f32)\n", nf, dir, LW, LH, HW, HH);
  free(lr); free(hr);
  return 0;
}
