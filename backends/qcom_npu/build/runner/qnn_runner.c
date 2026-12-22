/*
 * qnn_runner - minimal Qualcomm HTP (QNN) inference runner for the CFSS/Weixuan NPU backend.
 *
 * Loads a QNN context binary produced by qnn-context-binary-generator (HTP v81/v79),
 * runs single-frame offline inference, and exposes a tiny daemon control surface:
 *
 *   qnn_runner probe [package]
 *   qnn_runner start <package>
 *   qnn_runner stop  <package>
 *   qnn_runner status
 *   qnn_runner run   --model sr_x2.bin --input in.raw --output out.raw [--repeat N]
 *
 * Build: see build.sh (NDK r27b, arm64-v8a, links nothing from the SDK statically;
 * libQnnHtp.so / libQnnSystem.so are dlopen'ed from --qnn-lib-dir).
 */
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <libgen.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/mman.h>
#include <sys/types.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>
#include <math.h>
#include <poll.h>
#include <dirent.h>
#include <strings.h>

#include "QnnInterface.h"
#include "QnnDevice.h"
#include "QnnTypes.h"
#include "QnnLog.h"
#include "System/QnnSystemInterface.h"

/* ------------------------------------------------------------------ config */
typedef struct {
  const char* qnn_lib_dir;
  const char* models_dir;
  const char* model;      /* sr_x2.bin / flow.bin */
  const char* input;
  const char* output;
  const char* mode;       /* sr | flow */
  const char* scale;      /* 1.5 | 2 */
  const char* tile;       /* WxH */
  const char* ipc;
  const char* perf_profile;   /* HTP perf_profile (default env CFSS_HTP_PERF_PROFILE or "balanced") */
  const char* static_threshold; /* MAD threshold for static-frame skip (0 = off) */
  const char* soc_model;      /* HTP soc id for extensions device config (default 87 = SM8850) */
  int perf_auto;              /* idle + thermal auto profile policy */
  int in_fd;                  /* -1 = use --input file */
  int out_fd;                 /* -1 = use --output file */
  int repeat;
  int out_fp32;
  int in_nchw;
  int log_level;          /* 0 error,1 warn,2 info */
} opts_t;

static opts_t g_opt = {
    .qnn_lib_dir = NULL,
    .models_dir = "/data/local/tmp/wxpt/models",
    .model = NULL,
    .input = NULL,
    .output = NULL,
    .mode = "sr",
    .scale = "2",
    .tile = "256x256",
    .ipc = NULL,
    .perf_profile = NULL,
    .static_threshold = NULL,
    .soc_model = NULL,
    .perf_auto = 0,
    .in_fd = -1,
    .out_fd = -1,
    .repeat = 1,
    .out_fp32 = 1,
    .in_nchw = 0,
    .log_level = 1,
};

static QnnInterface_t* g_qnn_if = NULL;
static QnnSystemInterface_t* g_sys_if = NULL;
static void* g_htp_lib = NULL;
static void* g_sys_lib = NULL;

#define LOGI(...) do { if (g_opt.log_level >= 2) { fprintf(stderr, "[I] " __VA_ARGS__); fputc('\n', stderr); } } while (0)
#define LOGW(...) do { if (g_opt.log_level >= 1) { fprintf(stderr, "[W] " __VA_ARGS__); fputc('\n', stderr); } } while (0)
#define LOGE(...) do { fprintf(stderr, "[E] " __VA_ARGS__); fputc('\n', stderr); } while (0)

static uint64_t now_us(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000000ull + (uint64_t)ts.tv_nsec / 1000ull;
}

static char* path_join(const char* a, const char* b) {
  if (!a) return strdup(b);
  size_t n = strlen(a) + strlen(b) + 2;
  char* p = (char*)malloc(n);
  snprintf(p, n, "%s/%s", a, b);
  return p;
}

static void qnn_log_cb(const char* fmt, QnnLog_Level_t level, uint64_t ts, va_list args) {
  (void)ts;
  if (g_opt.log_level < 2 && level > QNN_LOG_LEVEL_WARN) return;
  const char* tag = level <= QNN_LOG_LEVEL_ERROR ? "E" : (level == QNN_LOG_LEVEL_WARN ? "W" : "I");
  fprintf(stderr, "[qnn%s] ", tag);
  vfprintf(stderr, fmt, args);
  fputc('\n', stderr);
}

/* ------------------------------------------------------- interface loading */
static int load_qnn(const char* lib_dir) {
  char* htp_path = path_join(lib_dir, "libQnnHtp.so");
  char* sys_path = path_join(lib_dir, "libQnnSystem.so");
  g_htp_lib = dlopen(htp_path, RTLD_NOW | RTLD_GLOBAL);
  if (!g_htp_lib) {
    LOGE("dlopen %s failed: %s", htp_path, dlerror());
    free(htp_path); free(sys_path);
    return -1;
  }
  g_sys_lib = dlopen(sys_path, RTLD_NOW | RTLD_GLOBAL);
  if (!g_sys_lib) {
    LOGE("dlopen %s failed: %s", sys_path, dlerror());
    free(htp_path); free(sys_path);
    return -1;
  }
  free(htp_path); free(sys_path);

  typedef Qnn_ErrorHandle_t (*iface_get_providers_fn)(const QnnInterface_t***, uint32_t*);
  iface_get_providers_fn get_providers =
      (iface_get_providers_fn)dlsym(g_htp_lib, "QnnInterface_getProviders");
  if (!get_providers) { LOGE("QnnInterface_getProviders missing"); return -1; }
  QnnInterface_t** providers = NULL;
  uint32_t n = 0;
  if (get_providers((const QnnInterface_t***)&providers, &n) != QNN_SUCCESS || !providers || n == 0) {
    LOGE("QnnInterface_getProviders returned no provider"); return -1;
  }
  for (uint32_t i = 0; i < n; i++) {
    if (providers[i]->apiVersion.coreApiVersion.major == QNN_API_VERSION_MAJOR &&
        providers[i]->apiVersion.coreApiVersion.minor >= QNN_API_VERSION_MINOR) {
      g_qnn_if = providers[i];
      break;
    }
  }
  if (!g_qnn_if) g_qnn_if = providers[0];

  typedef Qnn_ErrorHandle_t (*sys_get_providers_fn)(const QnnSystemInterface_t***, uint32_t*);
  sys_get_providers_fn get_sys_providers =
      (sys_get_providers_fn)dlsym(g_sys_lib, "QnnSystemInterface_getProviders");
  if (!get_sys_providers) { LOGE("QnnSystemInterface_getProviders missing"); return -1; }
  QnnSystemInterface_t** sprov = NULL;
  uint32_t sn = 0;
  if (get_sys_providers((const QnnSystemInterface_t***)&sprov, &sn) != QNN_SUCCESS || !sprov || sn == 0) {
    LOGE("QnnSystemInterface_getProviders returned no provider"); return -1;
  }
  g_sys_if = sprov[0];
  LOGI("QNN interfaces loaded (backend api %u.%u, system api %u.%u)",
       g_qnn_if->apiVersion.coreApiVersion.major, g_qnn_if->apiVersion.coreApiVersion.minor,
       g_sys_if->systemApiVersion.major, g_sys_if->systemApiVersion.minor);
  return 0;
}

/* ------------------------------------------------------------- io helpers */
static int read_file(const char* path, uint8_t** buf, size_t* size) {
  FILE* f = fopen(path, "rb");
  if (!f) { LOGE("open %s: %s", path, strerror(errno)); return -1; }
  fseek(f, 0, SEEK_END);
  long len = ftell(f);
  fseek(f, 0, SEEK_SET);
  if (len <= 0) { fclose(f); LOGE("%s is empty", path); return -1; }
  *buf = (uint8_t*)malloc((size_t)len);
  if (!*buf) { fclose(f); return -1; }
  if (fread(*buf, 1, (size_t)len, f) != (size_t)len) { fclose(f); free(*buf); return -1; }
  fclose(f);
  *size = (size_t)len;
  return 0;
}

static int write_file(const char* path, const void* buf, size_t size) {
  FILE* f = fopen(path, "wb");
  if (!f) { LOGE("create %s: %s", path, strerror(errno)); return -1; }
  size_t w = fwrite(buf, 1, size, f);
  fclose(f);
  return w == size ? 0 : -1;
}

static size_t dtype_size(Qnn_DataType_t dt) {
  switch (dt) {
    case QNN_DATATYPE_FLOAT_32: return 4;
    case QNN_DATATYPE_FLOAT_16: return 2;
    case QNN_DATATYPE_UINT_8:
    case QNN_DATATYPE_INT_8:
    case QNN_DATATYPE_SFIXED_POINT_8:
    case QNN_DATATYPE_UFIXED_POINT_8: return 1;
    case QNN_DATATYPE_UINT_16:
    case QNN_DATATYPE_INT_16:
    case QNN_DATATYPE_SFIXED_POINT_16:
    case QNN_DATATYPE_UFIXED_POINT_16: return 2;
    case QNN_DATATYPE_UINT_32:
    case QNN_DATATYPE_INT_32:
    case QNN_DATATYPE_SFIXED_POINT_32:
    case QNN_DATATYPE_UFIXED_POINT_32: return 4;
    default: return 0;
  }
}

/* float32 <-> float16 */
static uint16_t f32_to_f16(float v) {
  uint32_t x;
  memcpy(&x, &v, 4);
  uint32_t sign = (x >> 16) & 0x8000u;
  int32_t exp = (int32_t)((x >> 23) & 0xff) - 127 + 15;
  uint32_t mant = x & 0x7fffffu;
  if (((x >> 23) & 0xff) == 0xff) return (uint16_t)(sign | 0x7c00u | (mant ? 0x200u : 0));
  if (exp >= 0x1f) return (uint16_t)(sign | 0x7c00u);
  if (exp <= 0) {
    if (exp < -10) return (uint16_t)sign;
    mant |= 0x800000u;
    int shift = 14 - exp;
    uint32_t m = mant >> shift;
    if (mant & (1u << (shift - 1))) m++;
    return (uint16_t)(sign | m);
  }
  uint32_t m = mant >> 13;
  if (mant & 0x1000u) { m++; if (m == 0x400u) { m = 0; exp++; } }
  if (exp >= 0x1f) return (uint16_t)(sign | 0x7c00u);
  return (uint16_t)(sign | ((uint32_t)exp << 10) | m);
}

static float f16_to_f32(uint16_t h) {
  uint32_t sign = (uint32_t)(h & 0x8000u) << 16;
  uint32_t exp = (h >> 10) & 0x1f;
  uint32_t mant = h & 0x3ffu;
  uint32_t x;
  if (exp == 0) {
    if (mant == 0) x = sign;
    else {
      int e = -1;
      do { mant <<= 1; e++; } while (!(mant & 0x400u));
      mant &= 0x3ffu;
      x = sign | ((uint32_t)(127 - 15 - e) << 23) | (mant << 13);
    }
  } else if (exp == 0x1f) {
    x = sign | 0x7f800000u | (mant << 13);
  } else {
    x = sign | ((exp - 15 + 127) << 23) | (mant << 13);
  }
  float f;
  memcpy(&f, &x, 4);
  return f;
}

/* ------------------------------------------------- HTP backend extensions */
/* perf_profile is only honored by libQnnHtpNetRunExtensions.so, which exposes a
 * C++ (libc++) IBackend interface. libhtpextshim.so (built with NDK clang++,
 * libc++) wraps it into the 4 extern "C" entry points below; we dlopen it at
 * runtime and fall back to plain deviceCreate(NULL) when unavailable. */
typedef void* (*htp_ext_open_fn)(const char*, void*, const char*, void*, int);
typedef void* (*htp_ext_devcfg_fn)(void*, uint32_t, uint32_t*);
typedef void (*htp_ext_after_dev_fn)(void*);
typedef void (*htp_ext_close_fn)(void*);

static void* g_shim_lib = NULL;
static void* g_ext = NULL;
static htp_ext_open_fn p_ext_open = NULL;
static htp_ext_devcfg_fn p_ext_devcfg = NULL;
static htp_ext_after_dev_fn p_ext_after_dev = NULL;
static htp_ext_close_fn p_ext_close = NULL;

static char g_perf_profile[32] = "balanced";
static int g_soc_model = 87;
static double g_static_threshold = 0.0;
static int g_perf_auto = 0;

static const char* const k_perf_profiles[] = {
    "burst", "balanced", "sustained_high_performance", "high_performance",
    "power_saver", "low_power_saver", "high_power_saver", "extreme_power_saver", NULL};

static const char* default_lib_dir(void);
static const char* runtime_dir(void);

static int profile_valid(const char* p) {
  if (!p) return 0;
  for (int i = 0; k_perf_profiles[i]; i++)
    if (!strcmp(p, k_perf_profiles[i])) return 1;
  return 0;
}

static const char* exe_dir(void) {
  static char buf[512];
  static int done = 0;
  if (done) return buf;
  ssize_t n = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
  if (n <= 0) { snprintf(buf, sizeof(buf), "."); done = 1; return buf; }
  buf[n] = 0;
  char* slash = strrchr(buf, '/');
  if (slash) *slash = 0; else snprintf(buf, sizeof(buf), ".");
  done = 1;
  return buf;
}

static int ext_load(void) {
  if (g_ext) return 0;
  if (!g_shim_lib) {
    char cand[600];
    const char* sp = getenv("CFSS_HTPEXT_SHIM");
    if (!sp || !*sp) {
      snprintf(cand, sizeof(cand), "%s/libhtpextshim.so", exe_dir());
      sp = cand;
    }
    g_shim_lib = dlopen(sp, RTLD_NOW | RTLD_LOCAL);
    if (!g_shim_lib) {
      snprintf(cand, sizeof(cand), "%s/runtime/libhtpextshim.so", exe_dir());
      g_shim_lib = dlopen(cand, RTLD_NOW | RTLD_LOCAL);
    }
    if (!g_shim_lib) {
      char* p2 = path_join(default_lib_dir(), "libhtpextshim.so");
      g_shim_lib = dlopen(p2, RTLD_NOW | RTLD_LOCAL);
      if (!g_shim_lib) LOGW("ext shim libhtpextshim.so not loaded (%s); perf_profile not applied", dlerror());
      free(p2);
      if (!g_shim_lib) return -1;
    }
    p_ext_open = (htp_ext_open_fn)dlsym(g_shim_lib, "htp_ext_open");
    p_ext_devcfg = (htp_ext_devcfg_fn)dlsym(g_shim_lib, "htp_ext_device_configs");
    p_ext_after_dev = (htp_ext_after_dev_fn)dlsym(g_shim_lib, "htp_ext_after_device");
    p_ext_close = (htp_ext_close_fn)dlsym(g_shim_lib, "htp_ext_close");
    if (!p_ext_open || !p_ext_devcfg || !p_ext_after_dev || !p_ext_close) {
      LOGE("ext shim symbols missing");
      g_shim_lib = NULL;
      return -1;
    }
  }
  char* ext_so = path_join(default_lib_dir(), "libQnnHtpNetRunExtensions.so");
  if (access(ext_so, R_OK) != 0) {
    LOGW("ext: %s not found; perf_profile not applied", ext_so);
    free(ext_so);
    return -1;
  }
  char json_path[600], body[256];
  const char* rt = runtime_dir();
  mkdir(rt, 0775);
  snprintf(json_path, sizeof(json_path), "%s/htp_ext_%s.json", rt, g_perf_profile);
  int blen = snprintf(body, sizeof(body),
                      "{\"devices\":[{\"cores\":[{\"perf_profile\":\"%s\"}]}]}", g_perf_profile);
  if (write_file(json_path, body, (size_t)blen) != 0) {
    LOGE("ext: cannot write %s", json_path);
    free(ext_so);
    return -1;
  }
  int lvl = g_opt.log_level >= 2 ? 4 : 2;
  g_ext = p_ext_open(ext_so, g_htp_lib, json_path, (void*)qnn_log_cb, lvl);
  free(ext_so);
  if (!g_ext) {
    LOGE("ext: loadConfig(%s) failed (perf_profile=%s)", json_path, g_perf_profile);
    return -1;
  }
  LOGI("ext: loaded %s perf_profile=%s", json_path, g_perf_profile);
  return 0;
}

static void ext_unload(void) {
  if (g_ext && p_ext_close) p_ext_close(g_ext);
  g_ext = NULL;
}

/* ---------------------------------------------------- context + execution */
typedef struct {
  Qnn_BackendHandle_t backend;
  Qnn_DeviceHandle_t device;
  Qnn_ContextHandle_t context;
  Qnn_LogHandle_t log;
  Qnn_GraphHandle_t graph;
  char graph_name[128];
  Qnn_Tensor_t* inputs;
  uint32_t num_in;
  Qnn_Tensor_t* outputs;
  uint32_t num_out;
} session_t;

static int tensor_dims(Qnn_Tensor_t* t, uint32_t** dims, uint32_t* rank, Qnn_DataType_t* dt) {
  if (t->version == QNN_TENSOR_VERSION_1) {
    *dims = t->v1.dimensions; *rank = t->v1.rank; *dt = t->v1.dataType;
  } else {
    *dims = t->v2.dimensions; *rank = t->v2.rank; *dt = t->v2.dataType;
  }
  return (*dims && *rank) ? 0 : -1;
}

static size_t tensor_elements(Qnn_Tensor_t* t) {
  uint32_t *dims, rank; Qnn_DataType_t dt;
  if (tensor_dims(t, &dims, &rank, &dt) != 0) return 0;
  size_t n = 1;
  for (uint32_t i = 0; i < rank; i++) n *= dims[i];
  return n;
}

static const char* tensor_name(Qnn_Tensor_t* t) {
  return t->version == QNN_TENSOR_VERSION_1 ? t->v1.name : t->v2.name;
}

/* Deep-copy metadata: graphInputs/graphOutputs returned by QnnSystem point into the
 * system-context/file buffers, which are freed before graphExecute. Keeping the
 * shallow `dimensions`/`name` pointers leaves dangling data (graphExecute then
 * reports "dim 1 mismatch: 512 != 0"). So copy rank/dims/name into owned memory. */
static int clone_tensor(Qnn_Tensor_t* dst, Qnn_Tensor_t* src, void* buf, size_t bytes) {
  memset(dst, 0, sizeof(*dst));
  dst->version = QNN_TENSOR_VERSION_1;
  uint32_t src_rank = 0;
  uint32_t* src_dims = NULL;
  const char* src_name = NULL;
  if (src->version == QNN_TENSOR_VERSION_1) {
    dst->v1 = src->v1;
    src_rank = src->v1.rank;
    src_dims = src->v1.dimensions;
    src_name = src->v1.name;
  } else {
    dst->v1.id = src->v2.id;
    dst->v1.type = src->v2.type;
    dst->v1.dataFormat = src->v2.dataFormat;
    dst->v1.dataType = src->v2.dataType;
    dst->v1.quantizeParams = src->v2.quantizeParams;
    dst->v1.rank = src->v2.rank;
    src_rank = src->v2.rank;
    src_dims = src->v2.dimensions;
    src_name = src->v2.name;
  }
  dst->v1.name = src_name ? strdup(src_name) : NULL;
  if (src_rank && src_dims) {
    dst->v1.dimensions = (uint32_t*)calloc(src_rank, sizeof(uint32_t));
    memcpy(dst->v1.dimensions, src_dims, src_rank * sizeof(uint32_t));
  } else {
    dst->v1.dimensions = NULL;
  }
  dst->v1.memType = QNN_TENSORMEMTYPE_RAW;
  dst->v1.clientBuf.data = buf;
  dst->v1.clientBuf.dataSize = (uint32_t)bytes;
  return 0;
}

static void free_cloned_tensor(Qnn_Tensor_t* t) {
  if (!t) return;
  if (t->version == QNN_TENSOR_VERSION_1) {
    if (t->v1.name) free((void*)t->v1.name);
    if (t->v1.dimensions) free((void*)t->v1.dimensions);
    if (t->v1.clientBuf.data) free(t->v1.clientBuf.data);
  }
  memset(t, 0, sizeof(*t));
}

static void session_free(session_t* s) {
  if (!s) return;
  if (s->inputs) {
    for (uint32_t i = 0; i < s->num_in; i++) free_cloned_tensor(&s->inputs[i]);
    free(s->inputs); s->inputs = NULL;
  }
  if (s->outputs) {
    for (uint32_t i = 0; i < s->num_out; i++) free_cloned_tensor(&s->outputs[i]);
    free(s->outputs); s->outputs = NULL;
  }
  if (g_qnn_if) {
    if (s->context) g_qnn_if->QNN_INTERFACE_VER_NAME.contextFree(s->context, NULL);
    if (s->device) g_qnn_if->QNN_INTERFACE_VER_NAME.deviceFree(s->device);
    if (s->backend) g_qnn_if->QNN_INTERFACE_VER_NAME.backendFree(s->backend);
    if (s->log) g_qnn_if->QNN_INTERFACE_VER_NAME.logFree(s->log);
  }
  memset(s, 0, sizeof(*s));
}

static int session_open(session_t* s, const char* ctx_path, const char* graph_name_hint) {
  memset(s, 0, sizeof(*s));
  QNN_INTERFACE_VER_TYPE api = g_qnn_if->QNN_INTERFACE_VER_NAME;

  if (api.logCreate) {
    if (api.logCreate(qnn_log_cb, QNN_LOG_LEVEL_WARN, &s->log) != QNN_SUCCESS) s->log = NULL;
  }
  if (api.backendCreate(NULL, (const QnnBackend_Config_t**)NULL, &s->backend) != QNN_SUCCESS) {
    LOGE("backendCreate failed");
    return -1;
  }
  if (api.deviceCreate) {
    Qnn_ErrorHandle_t rc;
    QnnDevice_Config_t** cfgs = NULL;
    uint32_t ncfg = 0;
    if (g_ext && p_ext_devcfg) cfgs = (QnnDevice_Config_t**)p_ext_devcfg(g_ext, (uint32_t)g_soc_model, &ncfg);
    if (cfgs && ncfg > 0) {
      rc = api.deviceCreate(s->log, (const QnnDevice_Config_t**)cfgs, &s->device);
      if (p_ext_after_dev) p_ext_after_dev(g_ext);
      LOGI("deviceCreate with %u ext config(s) (perf_profile=%s) rc=0x%llx", ncfg, g_perf_profile, (unsigned long long)rc);
    } else {
      rc = api.deviceCreate(s->log, NULL, &s->device);
    }
    if (rc != QNN_SUCCESS && rc != QNN_DEVICE_ERROR_UNSUPPORTED_FEATURE) {
      LOGW("deviceCreate rc=0x%llx (continuing)", (unsigned long long)rc);
      s->device = NULL;
    }
  }

  uint8_t* buf = NULL; size_t size = 0;
  if (read_file(ctx_path, &buf, &size) != 0) return -1;

  QnnSystemContext_Handle_t sys = NULL;
  if (g_sys_if->QNN_SYSTEM_INTERFACE_VER_NAME.systemContextCreate(&sys) != QNN_SUCCESS) {
    LOGE("systemContextCreate failed"); free(buf); return -1;
  }
  const QnnSystemContext_BinaryInfo_t* info = NULL;
  Qnn_ContextBinarySize_t info_size = 0;
  if (g_sys_if->QNN_SYSTEM_INTERFACE_VER_NAME.systemContextGetBinaryInfo(
          sys, buf, size, &info, &info_size) != QNN_SUCCESS || !info) {
    LOGE("systemContextGetBinaryInfo failed"); free(buf); return -1;
  }
  QnnSystemContext_GraphInfo_t* graphs = NULL;
  uint32_t num_graphs = 0;
  if (info->version == QNN_SYSTEM_CONTEXT_BINARY_INFO_VERSION_3) {
    graphs = info->contextBinaryInfoV3.graphs;
    num_graphs = info->contextBinaryInfoV3.numGraphs;
  } else if (info->version == QNN_SYSTEM_CONTEXT_BINARY_INFO_VERSION_2) {
    graphs = info->contextBinaryInfoV2.graphs;
    num_graphs = info->contextBinaryInfoV2.numGraphs;
  } else {
    graphs = info->contextBinaryInfoV1.graphs;
    num_graphs = info->contextBinaryInfoV1.numGraphs;
  }
  if (!num_graphs) { LOGE("no graph in context binary"); free(buf); return -1; }

  QnnSystemContext_GraphInfoV3_t g0;
  if (graphs[0].version == QNN_SYSTEM_CONTEXT_GRAPH_INFO_VERSION_3) {
    g0.graphName = graphs[0].graphInfoV3.graphName;
    g0.graphInputs = graphs[0].graphInfoV3.graphInputs;
    g0.numGraphInputs = graphs[0].graphInfoV3.numGraphInputs;
    g0.graphOutputs = graphs[0].graphInfoV3.graphOutputs;
    g0.numGraphOutputs = graphs[0].graphInfoV3.numGraphOutputs;
  } else if (graphs[0].version == QNN_SYSTEM_CONTEXT_GRAPH_INFO_VERSION_2) {
    g0.graphName = graphs[0].graphInfoV2.graphName;
    g0.graphInputs = graphs[0].graphInfoV2.graphInputs;
    g0.numGraphInputs = graphs[0].graphInfoV2.numGraphInputs;
    g0.graphOutputs = graphs[0].graphInfoV2.graphOutputs;
    g0.numGraphOutputs = graphs[0].graphInfoV2.numGraphOutputs;
  } else {
    g0.graphName = graphs[0].graphInfoV1.graphName;
    g0.graphInputs = graphs[0].graphInfoV1.graphInputs;
    g0.numGraphInputs = graphs[0].graphInfoV1.numGraphInputs;
    g0.graphOutputs = graphs[0].graphInfoV1.graphOutputs;
    g0.numGraphOutputs = graphs[0].graphInfoV1.numGraphOutputs;
  }
  snprintf(s->graph_name, sizeof(s->graph_name), "%s",
           graph_name_hint ? graph_name_hint : (g0.graphName ? g0.graphName : "graph"));
  LOGI("context %s: graph '%s' (%u in / %u out)", ctx_path, s->graph_name, g0.numGraphInputs,
       g0.numGraphOutputs);

  s->inputs = (Qnn_Tensor_t*)calloc(g0.numGraphInputs, sizeof(Qnn_Tensor_t));
  s->outputs = (Qnn_Tensor_t*)calloc(g0.numGraphOutputs, sizeof(Qnn_Tensor_t));
  s->num_in = g0.numGraphInputs;
  s->num_out = g0.numGraphOutputs;
  for (uint32_t i = 0; i < s->num_in; i++) {
    size_t bytes = tensor_elements(&g0.graphInputs[i]) * dtype_size(
        g0.graphInputs[i].version == QNN_TENSOR_VERSION_1 ? g0.graphInputs[i].v1.dataType
                                                          : g0.graphInputs[i].v2.dataType);
    void* b = calloc(1, bytes ? bytes : 1);
    clone_tensor(&s->inputs[i], &g0.graphInputs[i], b, bytes);
    LOGI("  input  %s: %zu elements, %zu bytes", tensor_name(&s->inputs[i]),
         tensor_elements(&s->inputs[i]), bytes);
  }
  for (uint32_t i = 0; i < s->num_out; i++) {
    size_t bytes = tensor_elements(&g0.graphOutputs[i]) * dtype_size(
        g0.graphOutputs[i].version == QNN_TENSOR_VERSION_1 ? g0.graphOutputs[i].v1.dataType
                                                           : g0.graphOutputs[i].v2.dataType);
    void* b = calloc(1, bytes ? bytes : 1);
    clone_tensor(&s->outputs[i], &g0.graphOutputs[i], b, bytes);
    LOGI("  output %s: %zu elements, %zu bytes", tensor_name(&s->outputs[i]),
         tensor_elements(&s->outputs[i]), bytes);
  }
  g_sys_if->QNN_SYSTEM_INTERFACE_VER_NAME.systemContextFree(sys);

  Qnn_ErrorHandle_t rc = api.contextCreateFromBinary(s->backend, s->device, NULL, buf, size,
                                                     &s->context, NULL);
  free(buf);
  if (rc != QNN_SUCCESS) { LOGE("contextCreateFromBinary failed 0x%llx", (unsigned long long)rc); return -1; }
  rc = api.graphRetrieve(s->context, s->graph_name, &s->graph);
  if (rc != QNN_SUCCESS) { LOGE("graphRetrieve('%s') failed 0x%llx", s->graph_name, (unsigned long long)rc); return -1; }
  return 0;
}

/* fill input tensor from float32 raw file, converting to the graph dtype */
static int fill_input(session_t* s, const uint8_t* raw, size_t raw_size) {
  Qnn_Tensor_t* t = &s->inputs[0];
  Qnn_DataType_t dt = t->version == QNN_TENSOR_VERSION_1 ? t->v1.dataType : t->v2.dataType;
  size_t n = tensor_elements(t);
  size_t need = n * 4;
  if (raw_size < need) {
    LOGE("input file too small: %zu < %zu bytes (expect %zu float32 values)", raw_size, need, n);
    return -1;
  }
  void* dst = t->version == QNN_TENSOR_VERSION_1 ? t->v1.clientBuf.data : t->v2.clientBuf.data;
  const float* src = (const float*)raw;
  if (dt == QNN_DATATYPE_FLOAT_32) {
    memcpy(dst, src, n * 4);
  } else if (dt == QNN_DATATYPE_FLOAT_16) {
    uint16_t* d = (uint16_t*)dst;
    for (size_t i = 0; i < n; i++) d[i] = f32_to_f16(src[i]);
  } else {
    LOGE("unsupported input dtype for raw float32 feed");
    return -1;
  }
  return 0;
}

static int write_all(int fd, const void* buf, size_t n) {
  const uint8_t* p = (const uint8_t*)buf;
  size_t off = 0;
  while (off < n) {
    ssize_t w = write(fd, p + off, n - off);
    if (w < 0) { if (errno == EINTR) continue; return -1; }
    off += (size_t)w;
  }
  return 0;
}

static int read_fd_all(int fd, uint8_t** buf, size_t* size) {
  size_t cap = 1u << 20, len = 0;
  uint8_t* b = (uint8_t*)malloc(cap);
  if (!b) return -1;
  for (;;) {
    if (len == cap) { cap *= 2; b = (uint8_t*)realloc(b, cap); if (!b) return -1; }
    ssize_t r = read(fd, b + len, cap - len);
    if (r < 0) { if (errno == EINTR) continue; free(b); return -1; }
    if (r == 0) break;
    len += (size_t)r;
  }
  *buf = b; *size = len;
  return 0;
}

/* write output tensor to an fd (0 allocation of the file path) */
static int dump_output_fd(session_t* s, int fd, int as_fp32) {
  Qnn_Tensor_t* t = &s->outputs[0];
  Qnn_DataType_t dt = t->version == QNN_TENSOR_VERSION_1 ? t->v1.dataType : t->v2.dataType;
  size_t n = tensor_elements(t);
  void* src = t->version == QNN_TENSOR_VERSION_1 ? t->v1.clientBuf.data : t->v2.clientBuf.data;
  if (dt == QNN_DATATYPE_FLOAT_32) return write_all(fd, src, n * 4);
  if (dt == QNN_DATATYPE_FLOAT_16 && as_fp32) {
    float* tmp = (float*)malloc(n * 4);
    const uint16_t* h = (const uint16_t*)src;
    for (size_t i = 0; i < n; i++) tmp[i] = f16_to_f32(h[i]);
    int rc = write_all(fd, tmp, n * 4);
    free(tmp);
    return rc;
  }
  if (dt == QNN_DATATYPE_FLOAT_16) return write_all(fd, src, n * 2);
  if (dt == QNN_DATATYPE_UFIXED_POINT_8 || dt == QNN_DATATYPE_UINT_8) return write_all(fd, src, n);
  return -1;
}

static int dump_output(session_t* s, const char* out_path, int as_fp32) {
  if (!out_path) return 0;
  int fd = open(out_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
  if (fd < 0) { LOGE("cannot open %s: %s", out_path, strerror(errno)); return -1; }
  int rc = dump_output_fd(s, fd, as_fp32);
  close(fd);
  return rc;
}

/* --------------------------------------------------- fast io (mem / fd) -- */
/* Every fast path keeps the same layout: [in: float32, n_in*4][out: float32, n_out*4].
 * The daemon writes the output right after the input, so one mmap (or one pair of
 * fds) replaces the open/read/write/close dance of the file based commands. */

static size_t in_feed_bytes(session_t* s) { return tensor_elements(&s->inputs[0]) * 4u; }

/* copy the output tensor (optionally converting fp16 -> fp32) into a caller buffer */
static int output_to_mem(session_t* s, uint8_t* out, size_t cap, int as_fp32, size_t* written) {
  Qnn_Tensor_t* t = &s->outputs[0];
  Qnn_DataType_t dt = t->version == QNN_TENSOR_VERSION_1 ? t->v1.dataType : t->v2.dataType;
  size_t n = tensor_elements(t);
  void* src = t->version == QNN_TENSOR_VERSION_1 ? t->v1.clientBuf.data : t->v2.clientBuf.data;
  size_t need;
  if (dt == QNN_DATATYPE_FLOAT_32) need = n * 4;
  else if (dt == QNN_DATATYPE_FLOAT_16) need = as_fp32 ? n * 4 : n * 2;
  else if (dt == QNN_DATATYPE_UFIXED_POINT_8 || dt == QNN_DATATYPE_UINT_8) need = n;
  else return -1;
  if (need > cap) { LOGE("output too small: %zu < %zu", cap, need); return -1; }
  if (dt == QNN_DATATYPE_FLOAT_32) {
    memcpy(out, src, need);
  } else if (dt == QNN_DATATYPE_FLOAT_16 && as_fp32) {
    const uint16_t* h = (const uint16_t*)src;
    float* d = (float*)out;
    for (size_t i = 0; i < n; i++) d[i] = f16_to_f32(h[i]);
  } else {
    memcpy(out, src, need);
  }
  if (written) *written = need;
  return 0;
}

static int exec_graph(session_t* s, double* ms_out) {
  QNN_INTERFACE_VER_TYPE api = g_qnn_if->QNN_INTERFACE_VER_NAME;
  uint64_t t0 = now_us();
  Qnn_ErrorHandle_t qrc = api.graphExecute(s->graph, s->inputs, s->num_in, s->outputs, s->num_out,
                                           NULL, NULL);
  uint64_t dt = now_us() - t0;
  if (qrc != QNN_SUCCESS) { LOGE("graphExecute failed 0x%llx", (unsigned long long)qrc); return 3; }
  if (ms_out) *ms_out = (double)dt / 1000.0;
  return 0;
}

/* one inference from any float32 input view straight into a memory buffer */
static int infer_mem(session_t* s, const uint8_t* in, size_t in_size, uint8_t* out, size_t out_cap,
                     int as_fp32, double* ms_out, size_t* out_len) {
  if (fill_input(s, in, in_size) != 0) return 2;
  int rc = exec_graph(s, ms_out);
  if (rc != 0) return rc;
  return output_to_mem(s, out, out_cap, as_fp32, out_len) == 0 ? 0 : 4;
}

/* -- shared memory: one mmap per (model, path), remapped only if the path changes -- */
typedef struct {
  char path[256];
  size_t len;
  void* addr;
} mmap_cache_t;

static void mmap_release(mmap_cache_t* m) {
  if (m->addr) munmap(m->addr, m->len);
  m->addr = NULL; m->len = 0; m->path[0] = 0;
}

static int mmap_get(mmap_cache_t* m, const char* path, size_t need, void** addr) {
  if (m->addr && strcmp(m->path, path) == 0 && m->len >= need) { *addr = m->addr; return 0; }
  mmap_release(m);
  int fd = open(path, O_RDWR | O_CREAT, 0666);
  if (fd < 0) { LOGE("mmap: open %s: %s", path, strerror(errno)); return -1; }
  struct stat stbuf;
  if (fstat(fd, &stbuf) != 0) { close(fd); return -1; }
  if ((size_t)stbuf.st_size < need) {
    if (ftruncate(fd, (off_t)need) != 0) {
      LOGE("mmap: ftruncate %s to %zu: %s", path, need, strerror(errno));
      close(fd); return -1;
    }
  }
  void* a = mmap(NULL, need, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  close(fd);
  if (a == MAP_FAILED) { LOGE("mmap: %s: %s", path, strerror(errno)); return -1; }
  m->addr = a; m->len = need;
  snprintf(m->path, sizeof(m->path), "%s", path);
  *addr = a;
  return 0;
}

/* --------------------------------------------------------------- commands */
static const char* default_lib_dir(void) {
  if (g_opt.qnn_lib_dir) return g_opt.qnn_lib_dir;
  static char buf[512];
  /* prefer the module runtime/ dir that sits next to this binary */
  char exe[512];
  ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
  if (n > 0) {
    exe[n] = 0;
    char* d = dirname(exe);
    snprintf(buf, sizeof(buf), "%s/runtime", d);
    struct stat st;
    if (stat(buf, &st) == 0) return buf;
  }
  return "/data/local/tmp/qnn/lib";
}

static int cmd_probe(const char* package) {
  (void)package;
  int rc = 0;
  if (load_qnn(default_lib_dir()) != 0) { printf("probe: FAIL (qnn libs)\n"); return 1; }
  printf("probe: qnn libs OK (%s)\n", default_lib_dir());
  mkdir(runtime_dir(), 0775);
  int ext_rc = ext_load();
  printf("probe: htp ext %s perf_profile=%s soc_model=%d\n", ext_rc == 0 ? "OK" : "NOT-APPLIED", g_perf_profile, g_soc_model);
  if (g_opt.models_dir) {
    char* p = path_join(g_opt.models_dir, "sr_x2.bin");
    struct stat st;
    int have_sr = (stat(p, &st) == 0);
    printf("probe: model %s %s\n", p, have_sr ? "OK" : "MISSING");
    if (!have_sr) rc = 1;
    free(p);
  }
  /* touch the HTP to prove the DSP is reachable */
  session_t s;
  char* ctx = path_join(g_opt.models_dir, g_opt.model ? g_opt.model : "sr_x2.bin");
  if (session_open(&s, ctx, NULL) == 0) {
    printf("probe: HTP context OK (graph %s)\n", s.graph_name);
    session_free(&s);
  } else {
    printf("probe: HTP FAIL\n");
    rc = 1;
  }
  free(ctx);
  printf("probe: %s\n", rc == 0 ? "READY" : "NOT-READY");
  return rc;
}

static int cmd_run(void) {
  if (load_qnn(default_lib_dir()) != 0) return 1;
  if (!g_opt.model || (!g_opt.input && g_opt.in_fd < 0)) { LOGE("run needs --model and --input (or --in-fd)"); return 1; }
  mkdir(runtime_dir(), 0775);
  ext_load();
  char* ctx = (g_opt.model[0] == '/') ? strdup(g_opt.model) : path_join(g_opt.models_dir, g_opt.model);

  uint8_t* raw = NULL; size_t raw_size = 0;
  if (g_opt.in_fd >= 0) {
    if (read_fd_all(g_opt.in_fd, &raw, &raw_size) != 0) { LOGE("read --in-fd %d failed", g_opt.in_fd); free(ctx); return 1; }
  } else if (read_file(g_opt.input, &raw, &raw_size) != 0) { free(ctx); return 1; }

  session_t s;
  if (session_open(&s, ctx, NULL) != 0) { free(ctx); free(raw); session_free(&s); return 1; }
  free(ctx);

  if (fill_input(&s, raw, raw_size) != 0) { free(raw); session_free(&s); return 1; }
  free(raw);

  QNN_INTERFACE_VER_TYPE api = g_qnn_if->QNN_INTERFACE_VER_NAME;
  int repeat = g_opt.repeat > 0 ? g_opt.repeat : 1;
  uint64_t sum = 0;
  for (int i = 0; i < repeat; i++) {
    uint64_t t0 = now_us();
    Qnn_ErrorHandle_t rc = api.graphExecute(s.graph, s.inputs, s.num_in, s.outputs, s.num_out,
                                            NULL, NULL);
    uint64_t dt = now_us() - t0;
    if (rc != QNN_SUCCESS) { LOGE("graphExecute failed 0x%llx", (unsigned long long)rc); session_free(&s); return 1; }
    sum += dt;
    printf("iter %d: %.3f ms\n", i, dt / 1000.0);
  }
  printf("npu_us_avg %.1f\n", (double)sum / repeat);
  printf("npu_ms_avg %.3f\n", (double)sum / repeat / 1000.0);

  int drc = (g_opt.out_fd >= 0) ? (dump_output_fd(&s, g_opt.out_fd, g_opt.out_fp32) == 0 ? 0 : -1)
                                 : dump_output(&s, g_opt.output, g_opt.out_fp32);
  if (drc != 0) {
    LOGE("failed to dump output");
    session_free(&s);
    return 1;
  }
  session_free(&s);
  return 0;
}

static const char* runtime_dir(void) {
  const char* d = getenv("CFSS_RUNTIME_DIR");
  return d && *d ? d : "/data/local/tmp/cfss";
}

static int pid_file_path(char* buf, size_t n, const char* pkg) {
  snprintf(buf, n, "%s/qnn_runner_%s.pid", runtime_dir(), pkg);
  return 0;
}

/* one inference: read float32 raw -> graphExecute (timed) -> write float32 raw.
 * returns 0 ok; 1 io; 2 input shape/dtype; 3 graphExecute; 4 output write */
static int run_one_ex(session_t* s, const char* in_path, const char* out_path, double* ms_out,
                      double* io_ms_out) {
  uint64_t t_io0 = now_us();
  uint8_t* raw = NULL; size_t raw_size = 0;
  if (read_file(in_path, &raw, &raw_size) != 0) return 1;
  int rc = fill_input(s, raw, raw_size);
  free(raw);
  if (rc != 0) return 2;
  double io_ms = (double)(now_us() - t_io0) / 1000.0;
  int erc = exec_graph(s, ms_out);
  if (erc != 0) return erc;
  uint64_t t_io1 = now_us();
  if (dump_output(s, out_path, 1) != 0) return 4;
  io_ms += (double)(now_us() - t_io1) / 1000.0;
  if (io_ms_out) *io_ms_out = io_ms;
  return 0;
}

static int run_one(session_t* s, const char* in_path, const char* out_path, double* ms_out) {
  return run_one_ex(s, in_path, out_path, ms_out, NULL);
}

/* ---- static-frame detector: mean |prev-next| over the 128x256x6 RGB pair ---- */
static double flow_mad_of(const uint8_t* raw, size_t raw_size, size_t* pixels_out) {
  size_t floats = raw_size / 4;
  size_t pixels = floats / 6;
  if (pixels > 128u * 256u) pixels = 128u * 256u;
  const float* p = (const float*)raw;
  double acc = 0.0;
  for (size_t i = 0; i < pixels; i++) {
    const float* q = p + i * 6;
    acc += fabs((double)(q[0] - q[3])) + fabs((double)(q[1] - q[4])) + fabs((double)(q[2] - q[5]));
  }
  if (pixels_out) *pixels_out = pixels;
  return pixels ? acc / (double)(pixels * 3u) : 0.0;
}

static size_t output_bytes(session_t* s, int as_fp32) {
  Qnn_Tensor_t* t = &s->outputs[0];
  Qnn_DataType_t dt = t->version == QNN_TENSOR_VERSION_1 ? t->v1.dataType : t->v2.dataType;
  size_t n = tensor_elements(t);
  if (dt == QNN_DATATYPE_FLOAT_32) return n * 4;
  if (dt == QNN_DATATYPE_FLOAT_16) return as_fp32 ? n * 4 : n * 2;
  return n;
}

static int write_zero_file(const char* path, size_t bytes) {
  int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
  if (fd < 0) return -1;
  static const float zeros[1024] = {0};
  size_t left = bytes;
  while (left > 0) {
    size_t n = left > sizeof(zeros) ? sizeof(zeros) : left;
    if (write_all(fd, zeros, n) != 0) { close(fd); return -1; }
    left -= n;
  }
  close(fd);
  return 0;
}

/* ---- thermal helper for the optional auto policy ---- */
static int read_max_temp_mc(void) {
  int best = -1;
  for (int z = 0; z < 64; z++) {
    char p[96];
    snprintf(p, sizeof(p), "/sys/class/thermal/thermal_zone%d/temp", z);
    FILE* f = fopen(p, "r");
    if (!f) continue;
    int v = -1;
    if (fscanf(f, "%d", &v) == 1 && v > best) best = v;
    fclose(f);
  }
  return best;
}

typedef struct {
  session_t sr;
  session_t fl;
  int sr_ok;
  int flow_ok;
  int sr_count;
  int flow_count;
  int static_skips;
  double sr_ms;    /* last SR daemon-side time (graphExecute only) */
  double flow_ms;
  double sr_rtt_ms; /* last SR round trip incl. raw file IO */
  double flow_rtt_ms;
  double sr_io_ms;   /* last SR read+write time (file or mmap path, excludes NPU) */
  double flow_io_ms;
  int sr_batch_total;
  int flow_batch_total;
  double threshold; /* MAD threshold, 0 = off */
  char flow_file[64];
} daemon_stats_t;

/* one mmap per model; created on first sr_mem/flow_mem and reused afterwards */
static mmap_cache_t g_sr_mm;
static mmap_cache_t g_fl_mm;

static void daemon_close_models(daemon_stats_t* st) {
  mmap_release(&g_sr_mm);
  mmap_release(&g_fl_mm);
  if (st->flow_ok) session_free(&st->fl);
  if (st->sr_ok) session_free(&st->sr);
  memset(&st->fl, 0, sizeof(st->fl));
  memset(&st->sr, 0, sizeof(st->sr));
  st->flow_ok = 0;
  st->sr_ok = 0;
}

static int daemon_open_models(daemon_stats_t* st, const char* sr_name) {
  memset(&st->sr, 0, sizeof(st->sr));
  memset(&st->fl, 0, sizeof(st->fl));
  st->sr_ok = 0;
  st->flow_ok = 0;
  char* sr_path = path_join(g_opt.models_dir, sr_name);
  if (session_open(&st->sr, sr_path, NULL) != 0) {
    LOGE("daemon: SR model %s failed to load", sr_path);
    free(sr_path);
    return -1;
  }
  free(sr_path);
  st->sr_ok = 1;
  LOGI("daemon: SR graph %s loaded", st->sr.graph_name);

  /* Flow model: follow the SR arch (v81 -> flow.bin, v79 -> flow_v79.bin).
   * A missing/broken flow model must NOT block SR. */
  snprintf(st->flow_file, sizeof(st->flow_file), "%s", strstr(sr_name, "v79") ? "flow_v79.bin" : "flow.bin");
  char* fl_path = path_join(g_opt.models_dir, st->flow_file);
  if (session_open(&st->fl, fl_path, NULL) == 0) {
    st->flow_ok = 1;
    LOGI("daemon: Flow graph %s loaded (%s)", st->fl.graph_name, st->flow_file);
  } else {
    LOGE("daemon: Flow model %s failed to load (SR still available)", fl_path);
    memset(&st->fl, 0, sizeof(st->fl));
  }
  free(fl_path);
  return 0;
}

/* tear down both sessions + HTP ext, apply new perf_profile, rebuild everything.
 * Rolls back to the previous profile if anything fails. */
static int daemon_switch_profile(daemon_stats_t* st, const char* newp, const char* sr_name) {
  char old[32];
  snprintf(old, sizeof(old), "%s", g_perf_profile);
  if (strcmp(old, newp) == 0) return 0;
  daemon_close_models(st);
  ext_unload();
  snprintf(g_perf_profile, sizeof(g_perf_profile), "%s", newp);
  int ok = (ext_load() == 0) && (daemon_open_models(st, sr_name) == 0);
  if (ok) {
    st->sr_ms = st->flow_ms = st->sr_rtt_ms = st->flow_rtt_ms = 0.0;
    LOGI("daemon: perf_profile switched %s -> %s", old, newp);
    return 0;
  }
  LOGE("daemon: perf_profile switch to %s failed, rolling back to %s", newp, old);
  daemon_close_models(st);
  ext_unload();
  snprintf(g_perf_profile, sizeof(g_perf_profile), "%s", old);
  ext_load();
  daemon_open_models(st, sr_name);
  return -1;
}

typedef struct {
  daemon_stats_t* st;
  const char* sr_name;
  int* auto_mode;
  int* idle_windows;
  char* base_copy;
  int rfd[2];
  int nrfd;
} dctx_t;

/* execute one text command. resp is filled with the single-line answer. */
static void handle_cmd(char* line, char* resp, size_t rn, dctx_t* ctx, int* quit) {
  daemon_stats_t* st = ctx->st;
  (void)rn;
    if (strncmp(line, "stop", 4) == 0 && (line[4] == 0 || line[4] == '\n' || line[4] == ' ')) {
      snprintf(resp, rn, "stopping\n");
      *quit = 1;
    } else if (strncmp(line, "stats", 5) == 0) {
      snprintf(resp, rn,
               "ok sr_loaded=%d flow_loaded=%d sr_ms=%.3f flow_ms=%.3f sr_count=%d flow_count=%d "
               "sr_rtt_ms=%.3f flow_rtt_ms=%.3f flow_model=%s perf_profile=%s static_threshold=%.6f "
               "static_skips=%d ext=%d auto=%d sr_io_ms=%.3f flow_io_ms=%.3f "
               "sr_batch=%d flow_batch=%d\n",
               st->sr_ok, st->flow_ok, st->sr_ms, st->flow_ms, st->sr_count, st->flow_count,
               st->sr_rtt_ms, st->flow_rtt_ms, st->flow_file, g_perf_profile, st->threshold,
               st->static_skips, g_ext != NULL, g_perf_auto, st->sr_io_ms, st->flow_io_ms,
               st->sr_batch_total, st->flow_batch_total);
    } else if (strncmp(line, "perf ", 5) == 0) {
      char np[32] = {0};
      if (sscanf(line + 5, "%31s", np) != 1) {
        snprintf(resp, rn, "err bad_args\n");
      } else {
        if (!strcmp(np, "default")) snprintf(np, sizeof(np), "high_performance");
        if (!profile_valid(np)) {
          snprintf(resp, rn, "err bad_profile %s\n", np);
        } else if (g_ext == NULL && ext_load() != 0) {
          snprintf(resp, rn, "err no_ext\n");
        } else if (daemon_switch_profile(st, np, ctx->sr_name) != 0) {
          snprintf(resp, rn, "err perf_failed (rolled back to %s)\n", g_perf_profile);
        } else {
          (*ctx->auto_mode) = 0;
          snprintf(ctx->base_copy, 32, "%s", g_perf_profile);
          snprintf(resp, rn, "ok perf_profile=%s\n", g_perf_profile);
        }
      }
    } else if (strncmp(line, "flowdiff ", 9) == 0) {
      char in_path[512] = {0}, out_json[512] = {0};
      if (sscanf(line + 9, "%511s %511s", in_path, out_json) == 2) {
        uint8_t* raw = NULL; size_t rs = 0;
        if (read_file(in_path, &raw, &rs) != 0) {
          snprintf(resp, rn, "err io\n");
        } else {
          size_t pix = 0;
          double mad = flow_mad_of(raw, rs, &pix);
          free(raw);
          int is_static = (st->threshold > 0 && mad < st->threshold) ? 1 : 0;
          char js[256];
          int jl = snprintf(js, sizeof(js),
                            "{\"mad\": %.6f, \"pixels\": %zu, \"threshold\": %.6f, \"static\": %s}\n",
                            mad, pix, st->threshold, is_static ? "true" : "false");
          if (write_file(out_json, js, (size_t)jl) != 0) {
            snprintf(resp, rn, "err io_json\n");
          } else {
            snprintf(resp, rn, "ok mad %.6f static %d\n", mad, is_static);
          }
        }
      } else {
        snprintf(resp, rn, "err bad_args\n");
      }
    } else if (strncmp(line, "sr ", 3) == 0) {
      char in_path[512] = {0}, out_path[512] = {0};
      if (sscanf(line + 3, "%511s %511s", in_path, out_path) == 2) {
        double ms = 0.0, ioms = 0.0;
        int rc = run_one_ex(&st->sr, in_path, out_path, &ms, &ioms);
        if (rc == 0) {
          st->sr_ms = ms; st->sr_io_ms = ioms; st->sr_count++;
          snprintf(resp, rn, "ok %.3f\n", ms);
        } else {
          snprintf(resp, rn, "err sr_failed code=%d\n", rc);
        }
      } else {
        snprintf(resp, rn, "err bad_args\n");
      }
    } else if (strncmp(line, "flow ", 5) == 0) {
      if (!st->flow_ok) {
        snprintf(resp, rn, "err no_flow_model\n");
      } else {
        char in_path[512] = {0}, out_path[512] = {0};
        double th = st->threshold;
        int nf = sscanf(line + 5, "%511s %511s %lf", in_path, out_path, &th);
        if (nf >= 2) {
          int is_static = 0;
          double mad = -1.0;
          if (th > 0) {
            uint8_t* raw = NULL; size_t rs = 0;
            if (read_file(in_path, &raw, &rs) == 0) {
              mad = flow_mad_of(raw, rs, NULL);
              free(raw);
              if (mad < th) is_static = 1;
            }
          }
          if (is_static) {
            uint64_t t0 = now_us();
            int wrc = write_zero_file(out_path, output_bytes(&st->fl, 1));
            double rtt = (double)(now_us() - t0) / 1000.0;
            if (wrc == 0) {
              st->static_skips++; st->flow_ms = 0.0; st->flow_rtt_ms = rtt;
              snprintf(resp, rn, "ok static %.6f\n", mad);
            } else {
              snprintf(resp, rn, "err flow_failed code=4\n");
            }
          } else {
            double ms = 0.0, ioms = 0.0;
            uint64_t t0 = now_us();
            int rc = run_one_ex(&st->fl, in_path, out_path, &ms, &ioms);
            if (rc == 0) {
              st->flow_ms = ms; st->flow_io_ms = ioms; st->flow_count++;
              st->flow_rtt_ms = (double)(now_us() - t0) / 1000.0;
              snprintf(resp, rn, "ok %.3f\n", ms);
            } else {
              snprintf(resp, rn, "err flow_failed code=%d\n", rc);
            }
          }
        } else {
          snprintf(resp, rn, "err bad_args\n");
        }
      }
    } else if (strncmp(line, "sr_batch ", 9) == 0 || strncmp(line, "flow_batch ", 11) == 0) {
      int is_flow = (line[0] == 'f');
      char* p = line + (is_flow ? 11 : 9);
      int pairs = 0, fail = -1, rc = 0;
      double npu = 0.0, io = 0.0;
      uint64_t t0 = now_us();
      session_t* ss = is_flow ? &st->fl : &st->sr;
      if (is_flow && !st->flow_ok) {
        snprintf(resp, rn, "err no_flow_model\n");
      } else {
      for (;;) {
        while (*p == ' ' || *p == '\t') p++;
        if (!*p || *p == '\n' || *p == '\r') break;
        if (pairs >= 32) { rc = -5; fail = pairs; break; }
        char in_path[512] = {0}, out_path[512] = {0};
        int used = 0;
        if (sscanf(p, "%511s %511s%n", in_path, out_path, &used) != 2) { rc = -6; fail = pairs; break; }
        p += used;
        double ms = 0.0, ioms = 0.0;
        int r = run_one_ex(ss, in_path, out_path, &ms, &ioms);
        if (r != 0) { rc = r; fail = pairs; break; }
        npu += ms; io += ioms; pairs++;
      }
      if (rc == 0) {
        if (is_flow) { st->flow_ms = pairs ? npu / pairs : 0.0; st->flow_io_ms = io / (pairs ? pairs : 1); st->flow_count += pairs; st->flow_batch_total += pairs; }
        else { st->sr_ms = pairs ? npu / pairs : 0.0; st->sr_io_ms = io / (pairs ? pairs : 1); st->sr_count += pairs; st->sr_batch_total += pairs; }
        snprintf(resp, rn, "ok %.3f n=%d npu=%.3f io=%.3f\n",
                 (double)(now_us() - t0) / 1000.0, pairs, npu, io);
      } else {
        snprintf(resp, rn, "err %s_failed code=%d pair=%d\n", is_flow ? "flow" : "sr", rc, fail);
      }
      }
    } else if (strncmp(line, "sr_mem ", 7) == 0 || strncmp(line, "flow_mem ", 9) == 0) {
      int is_flow = (line[0] == 'f');
      char pbuf[512] = {0};
      if (sscanf(line + (is_flow ? 9 : 7), "%511s", pbuf) != 1) {
        snprintf(resp, rn, "err bad_args\n");
      } else if (is_flow && !st->flow_ok) {
        snprintf(resp, rn, "err no_flow_model\n");
      } else {
        session_t* ss = is_flow ? &st->fl : &st->sr;
        mmap_cache_t* mm = is_flow ? &g_fl_mm : &g_sr_mm;
        size_t in_b = in_feed_bytes(ss), out_b = output_bytes(ss, 1), need = in_b + out_b;
        void* a = NULL;
        if (mmap_get(mm, pbuf, need, &a) != 0) {
          snprintf(resp, rn, "err mmap_failed\n");
        } else {
          uint64_t t0 = now_us();
          double ms = 0.0; size_t wl = 0;
          /* the caller already filled bytes [0,in_b) of the mapping */
          double io_in = 0.0;
          int rc = infer_mem(ss, (const uint8_t*)a, in_b, (uint8_t*)a + in_b, out_b, 1, &ms, &wl);
          double total = (double)(now_us() - t0) / 1000.0;
          if (rc == 0) {
            double ioms = io_in + (total - io_in - ms > 0 ? total - io_in - ms : 0.0);
            if (is_flow) { st->flow_ms = ms; st->flow_io_ms = ioms; st->flow_count++; }
            else { st->sr_ms = ms; st->sr_io_ms = ioms; st->sr_count++; }
            snprintf(resp, rn, "ok %.3f io %.3f bytes %zu total %.3f\n", ms, ioms, wl, total);
          } else {
            snprintf(resp, rn, "err %s_failed code=%d\n", is_flow ? "flow" : "sr", rc);
          }
        }
      }
    } else if (strncmp(line, "sr_fd", 5) == 0 || strncmp(line, "flow_fd", 7) == 0) {
      int is_flow = (line[0] == 'f');
      if (is_flow && !st->flow_ok) {
        snprintf(resp, rn, "err no_flow_model\n");
      } else if (ctx->nrfd < 1) {
        snprintf(resp, rn, "err no_fd\n");
      } else {
        session_t* ss = is_flow ? &st->fl : &st->sr;
        int fd_in = ctx->rfd[0];
        int fd_out = ctx->nrfd >= 2 ? ctx->rfd[1] : fd_in;
        size_t in_b = in_feed_bytes(ss), out_b = output_bytes(ss, 1);
        uint8_t* inb = (uint8_t*)malloc(in_b);
        uint8_t* outb = (uint8_t*)malloc(out_b);
        ssize_t got = inb ? pread(fd_in, inb, in_b, 0) : -1;
        if (!inb || !outb || got < (ssize_t)in_b) {
          snprintf(resp, rn, "err io_in got=%zd\n", got);
        } else {
          uint64_t t0 = now_us();
          double ms = 0.0; size_t wl = 0;
          int rc = infer_mem(ss, inb, in_b, outb, out_b, 1, &ms, &wl);
          if (rc == 0 && pwrite(fd_out, outb, wl, (fd_out == fd_in && ctx->nrfd < 2) ? (off_t)in_b : 0) != (ssize_t)wl) rc = 4;
          double total = (double)(now_us() - t0) / 1000.0;
          if (rc == 0) {
            double ioms = total > ms ? total - ms : 0.0;
            if (is_flow) { st->flow_ms = ms; st->flow_io_ms = ioms; st->flow_count++; }
            else { st->sr_ms = ms; st->sr_io_ms = ioms; st->sr_count++; }
            snprintf(resp, rn, "ok %.3f io %.3f bytes %zu\n", ms, ioms, wl);
          } else {
            snprintf(resp, rn, "err %s_failed code=%d\n", is_flow ? "flow" : "sr", rc);
          }
        }
        free(inb); free(outb);
      }
    } else {
      snprintf(resp, rn, "err unknown_cmd\n");
    }
}

/* Receive fds sent along with a command (SCM_RIGHTS). */
static ssize_t recv_maybe_fds(int c, void* buf, size_t cap, int* rfd, int* nrfd) {
  struct iovec iov;
  iov.iov_base = buf;
  iov.iov_len = cap;
  char cbuf[CMSG_SPACE(sizeof(int) * 2)];
  struct msghdr msg;
  memset(&msg, 0, sizeof(msg));
  msg.msg_iov = &iov;
  msg.msg_iovlen = 1;
  msg.msg_control = cbuf;
  msg.msg_controllen = sizeof(cbuf);
  *nrfd = 0;
  for (;;) {
    ssize_t n = recvmsg(c, &msg, 0);
    if (n < 0 && errno == EINTR) { msg.msg_controllen = sizeof(cbuf); continue; }
    if (n <= 0) return n;
    struct cmsghdr* cm;
    for (cm = CMSG_FIRSTHDR(&msg); cm; cm = CMSG_NXTHDR(&msg, cm)) {
      if (cm->cmsg_level == SOL_SOCKET && cm->cmsg_type == SCM_RIGHTS) {
        size_t cnt = (cm->cmsg_len - CMSG_LEN(0)) / sizeof(int);
        int* fds = (int*)CMSG_DATA(cm);
        for (size_t k = 0; k < cnt && *nrfd < 2; k++) rfd[(*nrfd)++] = fds[k];
      }
    }
    return n;
  }
}

/* One connection may carry several commands (long-lived connection).
 * A chunk without a trailing newline is treated as a complete command once no
 * further bytes are pending, so both "cmd\n" and bare "cmd" clients work. */
static int serve_connection(int c, dctx_t* ctx) {
  /* sr_batch accepts up to 32 path pairs; 2400 was tight for long paths */
  char buf[8192];
  size_t len = 0;
  int rfd[2] = {-1, -1};
  int nrfd = 0;
  for (;;) {
    size_t nl = len;
    for (size_t i = 0; i < len; i++) if (buf[i] == '\n') { nl = i; break; }
    if (nl == len) {
      struct pollfd pfd;
      pfd.fd = c; pfd.events = POLLIN; pfd.revents = 0;
      int have_more = (len > 0) ? (poll(&pfd, 1, 0) > 0) : 1;
      if (len > 0 && !have_more) {
        nl = len;                                  /* treat as a complete command */
      } else {
        if (len + 1 >= sizeof(buf)) { send(c, "err too_long\n", 14, 0); return 1; }
        int got = 0;
        ssize_t n = recv_maybe_fds(c, buf + len, sizeof(buf) - 1 - len, rfd + nrfd, &got);
        nrfd += got;
        if (n <= 0) {
          if (n < 0 && errno == EINTR) continue;
          if (len == 0) return 0;                  /* clean close */
          nl = len;
        } else {
          len += (size_t)n;
          continue;
        }
      }
    }
    buf[nl] = 0;
    /* trim trailing CR */
    size_t tl = nl;
    while (tl > 0 && (buf[tl - 1] == '\r' || buf[tl - 1] == ' ')) buf[--tl] = 0;

    if (tl == 3 && !strcmp(buf, "bye")) {
      send(c, "bye\n", 4, 0);
      for (int k = 0; k < nrfd; k++) if (rfd[k] >= 0) close(rfd[k]);
      return 0;
    }

    char resp[1400] = "err\n";
    int q = 0;
    ctx->nrfd = nrfd;
    ctx->rfd[0] = rfd[0];
    ctx->rfd[1] = rfd[1];
    handle_cmd(buf, resp, sizeof(resp), ctx, &q);
    ssize_t sn = send(c, resp, strlen(resp), 0);
    (void)sn;

    for (int k = 0; k < nrfd; k++) if (rfd[k] >= 0) close(rfd[k]);
    nrfd = 0; rfd[0] = rfd[1] = -1;

    size_t consumed = (nl < len) ? nl + 1 : len;
    if (consumed > len) consumed = len;
    memmove(buf, buf + consumed, len - consumed);
    len -= consumed;

    if (q) return 1;                               /* 'stop' -> daemon shutdown */
  }
}


static int cmd_start(const char* package) {
  mkdir(runtime_dir(), 0775);

  char sock_path[256];
  if (g_opt.ipc) {
    snprintf(sock_path, sizeof(sock_path), "%s", g_opt.ipc);
  } else {
    snprintf(sock_path, sizeof(sock_path), "%s/qnn_runner_%s.sock", runtime_dir(), package);
  }
  unlink(sock_path);
  int srv = socket(AF_UNIX, SOCK_STREAM, 0);
  if (srv < 0) { LOGE("socket: %s", strerror(errno)); return 1; }
  struct sockaddr_un addr;
  memset(&addr, 0, sizeof(addr));
  addr.sun_family = AF_UNIX;
  snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", sock_path);
  if (bind(srv, (struct sockaddr*)&addr, sizeof(addr)) != 0) {
    LOGE("bind %s: %s", sock_path, strerror(errno)); close(srv); return 1;
  }
  listen(srv, 4);

  /* readiness pipe: child reports 'R' after QNN + SR session are loaded */
  int rp[2];
  if (pipe(rp) != 0) { LOGE("pipe: %s", strerror(errno)); close(srv); return 1; }

  pid_t pid = fork();
  if (pid < 0) { LOGE("fork failed"); close(srv); return 1; }
  if (pid > 0) {
    /* parent: wait for the child to finish loading (up to 20 s) */
    close(rp[1]);
    close(srv);
    char st = 0;
    for (int i = 0; i < 200; i++) {
      ssize_t n = read(rp[0], &st, 1);
      if (n == 1) break;
      if (n == 0) break;              /* child died */
      if (errno != EINTR) break;
    }
    close(rp[0]);
    if (st != 'R') {
      LOGE("start: daemon failed to load SR model/socket %s", sock_path);
      return 1;
    }
    char pf[512];
    pid_file_path(pf, sizeof(pf), package);
    char tmp[64];
    int len = snprintf(tmp, sizeof(tmp), "%d\n", pid);
    write_file(pf, tmp, (size_t)len);
    printf("started pid %d, socket %s, pidfile %s\n", pid, sock_path, pf);
    return 0;
  }

  /* ---------------- child: everything QNN happens here, after fork ------- */
  close(rp[0]);
  setsid();
  signal(SIGPIPE, SIG_IGN);
  int devnull = open("/dev/null", O_RDWR);
  if (devnull >= 0) { dup2(devnull, 0); dup2(devnull, 1); close(devnull); }

  if (load_qnn(default_lib_dir()) != 0) {
    LOGE("daemon: load_qnn failed");
    _exit(1);
  }
  daemon_stats_t st;
  memset(&st, 0, sizeof(st));
  st.threshold = g_static_threshold;

  ext_load();  /* optional: ignore failure, deviceCreate(NULL) fallback */
  const char* sr_name = g_opt.model ? g_opt.model : "sr_x2.bin";
  if (daemon_open_models(&st, sr_name) != 0) _exit(1);

  char ready = 'R';
  ssize_t wn = write(rp[1], &ready, 1);
  (void)wn;
  close(rp[1]);

  /* ---- optional auto perf policy: idle -> low_power_saver, hot -> power_saver */
  const char* base_prof = g_perf_profile;
  char base_copy[32];
  snprintf(base_copy, sizeof(base_copy), "%s", g_perf_profile);
  int auto_mode = 0;      /* 0 = base, 1 = idle low_power_saver, 2 = hot power_saver */
  int idle_windows = 0;
  int idle_windows_max = 4;
  int temp_extreme_mc = 80000;
  {
    const char* e = getenv("CFSS_IDLE_WINDOWS");
    if (e && atoi(e) > 0) idle_windows_max = atoi(e);
    e = getenv("CFSS_TEMP_EXTREME_MC");
    if (e && atoi(e) > 0) temp_extreme_mc = atoi(e);
  }
  (void)base_prof;

  for (;;) {
    struct pollfd pfd;
    pfd.fd = srv; pfd.events = POLLIN; pfd.revents = 0;
    int pr = poll(&pfd, 1, 250);
    if (pr < 0) { if (errno == EINTR) continue; break; }
    if (pr == 0) {
      if (!g_perf_auto || !g_ext) continue;
      int temp = read_max_temp_mc();
      if (temp >= temp_extreme_mc && auto_mode != 2 && strcmp(g_perf_profile, "power_saver") != 0) {
        if (daemon_switch_profile(&st, "power_saver", sr_name) == 0) auto_mode = 2;
        idle_windows = 0;
      } else if (auto_mode == 0 && ++idle_windows >= idle_windows_max) {
        if (daemon_switch_profile(&st, "low_power_saver", sr_name) == 0) auto_mode = 1;
      }
      continue;
    }
    int c = accept(srv, NULL, NULL);
    if (c < 0) { if (errno == EINTR) continue; break; }
    dctx_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.st = &st;
    ctx.sr_name = sr_name;
    ctx.auto_mode = &auto_mode;
    ctx.idle_windows = &idle_windows;
    ctx.base_copy = base_copy;
    int quit = serve_connection(c, &ctx);
    close(c);
    if (quit) break;
    /* a served request wakes the auto policy back to the base profile */
    if (g_perf_auto && auto_mode != 0) {
      idle_windows = 0;
      if (daemon_switch_profile(&st, base_copy, sr_name) == 0) auto_mode = 0;
    } else if (g_perf_auto) {
      idle_windows = 0;
    }
  }
  close(srv);
  unlink(sock_path);
  char pf[512];
  pid_file_path(pf, sizeof(pf), package);
  unlink(pf);
  ext_unload();
  daemon_close_models(&st);
  _exit(0);
}

static int cmd_stop(const char* package) {
  char sock_path[512];
  snprintf(sock_path, sizeof(sock_path), "%s/qnn_runner_%s.sock", runtime_dir(), package);
  int stopped = 0;
  int c = socket(AF_UNIX, SOCK_STREAM, 0);
  if (c >= 0) {
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", sock_path);
    if (connect(c, (struct sockaddr*)&addr, sizeof(addr)) == 0) {
      send(c, "stop", 4, 0);
      char buf[32] = {0};
      recv(c, buf, sizeof(buf) - 1, 0);
      stopped = 1;
      printf("stop: requested via socket %s\n", sock_path);
    }
    close(c);
  }
  char pf[512];
  pid_file_path(pf, sizeof(pf), package);
  FILE* f = fopen(pf, "r");
  if (f) {
    int pid = 0;
    if (fscanf(f, "%d", &pid) == 1 && pid > 1) {
      if (!stopped) {
        kill(pid, SIGTERM);
        printf("stop: SIGTERM %d\n", pid);
      }
      for (int i = 0; i < 40; i++) {
        if (kill(pid, 0) != 0) break;
        usleep(50000);
      }
      if (kill(pid, 0) == 0) { kill(pid, SIGKILL); printf("stop: SIGKILL %d\n", pid); }
    }
    fclose(f);
    unlink(pf);
  }
  unlink(sock_path);
  printf("stop: done (%s)\n", package);
  return 0;
}

static int is_qnn_sock(const char* name) {
  size_t n = strlen(name);
  return strncmp(name, "qnn_runner_", 11) == 0 && n > 16 && !strcmp(name + n - 5, ".sock");
}

static int scan_sock_dir_ok(const char* path) { return path && path[0] && access(path, F_OK) == 0; }

static int scan_sock_dir(const char* dir, char* out, size_t n) {
  DIR* d = opendir(dir);
  if (!d) return 0;
  struct dirent* e;
  int found = 0;
  while ((e = readdir(d)) != NULL) {
    if (!is_qnn_sock(e->d_name)) continue;
    snprintf(out, n, "%s/%s", dir, e->d_name);
    if (access(out, F_OK) != 0) continue;
    found = 1;
    break;
  }
  closedir(d);
  return found;
}

/* locate the running daemon socket: --ipc, then CFSS_RUNTIME_DIR, then the
 * state dirs that backend.sh uses on device */
static int find_socket(char* out, size_t n) {
  out[0] = 0;
  if (g_opt.ipc) {
    if (strlen(g_opt.ipc) < sizeof(((struct sockaddr_un*)0)->sun_path)) {
      snprintf(out, n, "%s", g_opt.ipc);
      return 0;
    }
    return -1;
  }
  if (!scan_sock_dir(runtime_dir(), out, n)) {
    const char* roots[] = {"/data/local/tmp/cfss_qnn_state", NULL};
    for (int i = 0; roots[i] && !scan_sock_dir(roots[i], out, n); i++) {}
    if (out[0] == 0 || !scan_sock_dir_ok(out)) {
      /* search one level below /data/local/tmp/cfss_qnn_state */
      DIR* d = opendir("/data/local/tmp/cfss_qnn_state");
      if (d) {
        struct dirent* e;
        while ((e = readdir(d)) != NULL) {
          if (e->d_name[0] == '.') continue;
          char sub[400];
          snprintf(sub, sizeof(sub), "/data/local/tmp/cfss_qnn_state/%s", e->d_name);
          if (scan_sock_dir(sub, out, n)) break;
        }
        closedir(d);
      }
    }
    if (!scan_sock_dir_ok(out)) {
      if (!scan_sock_dir("/data/local/tmp/cfss", out, n)) scan_sock_dir("/data/local/tmp", out, n);
    }
  }
  return (out[0] && scan_sock_dir_ok(out)) ? 0 : -1;
}

static int ipc_request(const char* sock, const char* cmd, char* resp, size_t rn) {
  int c = socket(AF_UNIX, SOCK_STREAM, 0);
  if (c < 0) return -1;
  struct sockaddr_un addr;
  memset(&addr, 0, sizeof(addr));
  addr.sun_family = AF_UNIX;
  if (strlen(sock) >= sizeof(addr.sun_path)) { close(c); return -1; }
  snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", sock);
  if (connect(c, (struct sockaddr*)&addr, sizeof(addr)) != 0) { close(c); return -1; }
  send(c, cmd, strlen(cmd), 0);
  ssize_t r = recv(c, resp, rn - 1, 0);
  close(c);
  if (r <= 0) return -1;
  resp[r] = 0;
  return 0;
}

static int cmd_status(void) {
  printf("runtime_dir: %s\n", runtime_dir());
  printf("lib_dir: %s\n", default_lib_dir());
  printf("models_dir: %s\n", g_opt.models_dir ? g_opt.models_dir : "(unset)");
  char sock[256] = {0}, resp[512] = {0};
  if (find_socket(sock, sizeof(sock)) == 0 && ipc_request(sock, "stats", resp, sizeof(resp)) == 0) {
    printf("socket: %s\n", sock);
    printf("daemon: %s", resp);
  } else {
    printf("daemon: not running (no socket found)\n");
  }
  return 0;
}

static int cmd_perf_cli(const char* profile) {
  if (!profile) { LOGE("perf needs a profile name"); return 2; }
  char sock[256] = {0}, resp[512] = {0}, req[64];
  if (find_socket(sock, sizeof(sock)) != 0) { LOGE("perf: no daemon socket found"); return 1; }
  snprintf(req, sizeof(req), "perf %s", profile);
  if (ipc_request(sock, req, resp, sizeof(resp)) != 0) { LOGE("perf: request failed (%s)", sock); return 1; }
  printf("%s", resp);
  return strncmp(resp, "ok", 2) == 0 ? 0 : 1;
}

static int cmd_flowdiff_cli(const char* in_path, const char* out_json) {
  if (!in_path || !out_json) { LOGE("flowdiff needs <in.raw> <out.json>"); return 2; }
  uint8_t* raw = NULL; size_t rs = 0;
  if (read_file(in_path, &raw, &rs) != 0) { LOGE("flowdiff: cannot read %s", in_path); return 1; }
  size_t pix = 0;
  double mad = flow_mad_of(raw, rs, &pix);
  free(raw);
  int is_static = (g_static_threshold > 0 && mad < g_static_threshold) ? 1 : 0;
  char js[256];
  int jl = snprintf(js, sizeof(js),
                    "{\"mad\": %.6f, \"pixels\": %zu, \"threshold\": %.6f, \"static\": %s}\n",
                    mad, pix, g_static_threshold, is_static ? "true" : "false");
  if (write_file(out_json, js, (size_t)jl) != 0) { LOGE("flowdiff: cannot write %s", out_json); return 1; }
  printf("mad=%.6f pixels=%zu threshold=%.6f static=%d\n", mad, pix, g_static_threshold, is_static);
  return 0;
}

static void usage(void) {
  printf(
      "qnn_runner <command> [options]\n"
      "  probe [package]      check QNN libs + HTP + ext + model availability\n"
      "  start <package>      daemonize, load SR+Flow in the child, serve IPC on the socket\n"
      "                       commands: sr <in.raw> <out.raw> | flow <in.raw> <out.raw> [threshold]\n"
      "                                 flowdiff <in.raw> <out.json> | perf <profile> | stats | stop\n"
      "  stop  <package>      idempotent stop, frees QNN context\n"
      "  status               print paths/state + daemon stats (auto-discovers socket)\n"
      "  perf <profile>       hot-switch perf_profile of the running daemon\n"
      "                       (burst|balanced|sustained_high_performance|high_performance|\n"
      "                        power_saver|low_power_saver|high_power_saver|extreme_power_saver)\n"
      "  flowdiff <in> <json> compute prev/next MAD locally, write json, print mad/static\n"
      "  run                  offline single-frame inference\n"
      "options:\n"
      "  --qnn-lib-dir <dir>  dir containing libQnnHtp.so / libQnnSystem.so\n"
      "  --models-dir <dir>   dir containing sr_x2.bin / flow.bin\n"
      "  --model <file>       context binary name or absolute path\n"
      "  --input <raw>        float32 raw input (NHWC by default)\n"
      "  --output <raw>       output raw path (float32 unless --out-fp16)\n"
      "  --in-fd <n>          read input from an already-open fd (e.g. memfd), takes precedence over --input\n"
      "  --out-fd <n>         write output to an already-open fd, takes precedence over --output\n"
      "  --perf-profile <p>   HTP perf_profile (default env CFSS_HTP_PERF_PROFILE or balanced)\n"
      "  --perf-auto          enable idle->low_power_saver / thermal->power_saver policy (env CFSS_HTP_PERF_AUTO=1)\n"
      "  --static-threshold <v>  MAD threshold for static-frame skip (default env CFSS_STATIC_THRESHOLD or 0=off)\n"
      "  --soc-model <id>     HTP soc model for ext device config (default 87 = SM8850 / v81)\n"
      "  --repeat N           repeat inference N times\n"
      "  --mode sr|flow       informational\n"
      "  --scale 1.5|2        informational for sr\n"
      "  --tile WxH           informational tile size\n"
      "  --ipc <unix socket>  override control socket path\n"
      "  --log info|warn      stderr verbosity\n");
}

int main(int argc, char** argv) {
  if (argc < 2) { usage(); return 2; }
  const char* cmd = argv[1];
  const char* pos[4] = {0};
  int npos = 0;

  for (int i = 2; i < argc; i++) {
    const char* a = argv[i];
    if (a[0] != '-') { if (npos < 4) pos[npos++] = a; continue; }
    if (!strcmp(a, "--qnn-lib-dir") && i + 1 < argc) g_opt.qnn_lib_dir = argv[++i];
    else if (!strcmp(a, "--models-dir") && i + 1 < argc) g_opt.models_dir = argv[++i];
    else if (!strcmp(a, "--model") && i + 1 < argc) g_opt.model = argv[++i];
    else if (!strcmp(a, "--input") && i + 1 < argc) g_opt.input = argv[++i];
    else if (!strcmp(a, "--output") && i + 1 < argc) g_opt.output = argv[++i];
    else if (!strcmp(a, "--mode") && i + 1 < argc) g_opt.mode = argv[++i];
    else if (!strcmp(a, "--scale") && i + 1 < argc) g_opt.scale = argv[++i];
    else if (!strcmp(a, "--tile") && i + 1 < argc) g_opt.tile = argv[++i];
    else if (!strcmp(a, "--ipc") && i + 1 < argc) g_opt.ipc = argv[++i];
    else if (!strcmp(a, "--repeat") && i + 1 < argc) g_opt.repeat = atoi(argv[++i]);
    else if (!strcmp(a, "--out-fp16")) g_opt.out_fp32 = 0;
    else if (!strcmp(a, "--in-nchw")) g_opt.in_nchw = 1;
    else if (!strcmp(a, "--in-fd") && i + 1 < argc) g_opt.in_fd = atoi(argv[++i]);
    else if (!strcmp(a, "--out-fd") && i + 1 < argc) g_opt.out_fd = atoi(argv[++i]);
    else if (!strcmp(a, "--perf-profile") && i + 1 < argc) g_opt.perf_profile = argv[++i];
    else if (!strcmp(a, "--perf-auto")) g_opt.perf_auto = 1;
    else if (!strcmp(a, "--static-threshold") && i + 1 < argc) g_opt.static_threshold = argv[++i];
    else if (!strcmp(a, "--soc-model") && i + 1 < argc) g_opt.soc_model = argv[++i];
    else if (!strcmp(a, "--log") && i + 1 < argc) g_opt.log_level = strcmp(argv[++i], "info") == 0 ? 2 : 1;
    else if (!strcmp(a, "-h") || !strcmp(a, "--help")) { usage(); return 0; }
  }

  const char* package = npos > 0 ? pos[0] : NULL;

  /* resolve perf_profile / static threshold / soc model / auto from args + env */
  const char* pp = g_opt.perf_profile;
  if (!pp || !*pp) pp = getenv("CFSS_HTP_PERF_PROFILE");
  if (!pp || !*pp) pp = "balanced";
  if (!strcmp(pp, "default")) pp = "high_performance";
  if (!profile_valid(pp)) { LOGE("invalid perf profile '%s'", pp); return 2; }
  snprintf(g_perf_profile, sizeof(g_perf_profile), "%s", pp);
  const char* sm = g_opt.soc_model ? g_opt.soc_model : getenv("CFSS_HTP_SOC_MODEL");
  if (sm && atoi(sm) > 0) g_soc_model = atoi(sm);
  const char* th = g_opt.static_threshold ? g_opt.static_threshold : getenv("CFSS_STATIC_THRESHOLD");
  if (th && atof(th) > 0) g_static_threshold = atof(th);
  const char* pa = getenv("CFSS_HTP_PERF_AUTO");
  if (g_opt.perf_auto || (pa && (!strcmp(pa, "1") || !strcasecmp(pa, "true")))) g_perf_auto = 1;

  if (!strcmp(cmd, "probe")) return cmd_probe(package);
  if (!strcmp(cmd, "run")) return cmd_run();
  if (!strcmp(cmd, "start")) return cmd_start(package ? package : "default");
  if (!strcmp(cmd, "stop")) return cmd_stop(package ? package : "default");
  if (!strcmp(cmd, "status") || !strcmp(cmd, "stats")) return cmd_status();
  if (!strcmp(cmd, "perf")) return cmd_perf_cli(package);
  if (!strcmp(cmd, "flowdiff")) return cmd_flowdiff_cli(pos[0], pos[1]);
  usage();
  return 2;
}
