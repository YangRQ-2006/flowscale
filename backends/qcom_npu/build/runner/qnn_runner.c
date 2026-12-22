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
#include <sys/types.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include "QnnInterface.h"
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
    Qnn_ErrorHandle_t rc = api.deviceCreate(s->log, NULL, &s->device);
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

static int dump_output(session_t* s, const char* out_path, int as_fp32) {
  Qnn_Tensor_t* t = &s->outputs[0];
  Qnn_DataType_t dt = t->version == QNN_TENSOR_VERSION_1 ? t->v1.dataType : t->v2.dataType;
  size_t n = tensor_elements(t);
  void* src = t->version == QNN_TENSOR_VERSION_1 ? t->v1.clientBuf.data : t->v2.clientBuf.data;
  if (!out_path) return 0;
  if (dt == QNN_DATATYPE_FLOAT_32) return write_file(out_path, src, n * 4);
  if (dt == QNN_DATATYPE_FLOAT_16 && as_fp32) {
    float* tmp = (float*)malloc(n * 4);
    const uint16_t* h = (const uint16_t*)src;
    for (size_t i = 0; i < n; i++) tmp[i] = f16_to_f32(h[i]);
    int rc = write_file(out_path, tmp, n * 4);
    free(tmp);
    return rc;
  }
  if (dt == QNN_DATATYPE_FLOAT_16) return write_file(out_path, src, n * 2);
  if (dt == QNN_DATATYPE_UFIXED_POINT_8 || dt == QNN_DATATYPE_UINT_8) return write_file(out_path, src, n);
  return -1;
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
  if (!g_opt.model || !g_opt.input) { LOGE("run needs --model and --input"); return 1; }
  char* ctx = (g_opt.model[0] == '/') ? strdup(g_opt.model) : path_join(g_opt.models_dir, g_opt.model);

  uint8_t* raw = NULL; size_t raw_size = 0;
  if (read_file(g_opt.input, &raw, &raw_size) != 0) { free(ctx); return 1; }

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

  if (dump_output(&s, g_opt.output, g_opt.out_fp32) != 0) {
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
static int run_one(session_t* s, const char* in_path, const char* out_path, double* ms_out) {
  uint8_t* raw = NULL; size_t raw_size = 0;
  if (read_file(in_path, &raw, &raw_size) != 0) return 1;
  int rc = fill_input(s, raw, raw_size);
  free(raw);
  if (rc != 0) return 2;
  QNN_INTERFACE_VER_TYPE api = g_qnn_if->QNN_INTERFACE_VER_NAME;
  uint64_t t0 = now_us();
  Qnn_ErrorHandle_t qrc = api.graphExecute(s->graph, s->inputs, s->num_in, s->outputs, s->num_out,
                                           NULL, NULL);
  uint64_t dt = now_us() - t0;
  if (qrc != QNN_SUCCESS) {
    LOGE("graphExecute failed 0x%llx", (unsigned long long)qrc);
    return 3;
  }
  if (ms_out) *ms_out = (double)dt / 1000.0;
  if (dump_output(s, out_path, 1) != 0) return 4;
  return 0;
}

typedef struct {
  int sr_ok;
  int flow_ok;
  int sr_count;
  int flow_count;
  double sr_ms;    /* last SR daemon-side time (graphExecute only) */
  double flow_ms;
  double sr_rtt_ms; /* last SR round trip incl. raw file IO */
  double flow_rtt_ms;
  char flow_file[64];
} daemon_stats_t;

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

  const char* sr_name = g_opt.model ? g_opt.model : "sr_x2.bin";
  session_t sr;
  char* sr_path = path_join(g_opt.models_dir, sr_name);
  if (session_open(&sr, sr_path, NULL) != 0) {
    LOGE("daemon: SR model %s failed to load", sr_path);
    free(sr_path);
    _exit(1);
  }
  free(sr_path);
  st.sr_ok = 1;
  LOGI("daemon: SR graph %s loaded", sr.graph_name);

  /* Flow model: follow the SR arch (v81 -> flow.bin, v79 -> flow_v79.bin).
   * A missing/broken flow model must NOT block SR. */
  snprintf(st.flow_file, sizeof(st.flow_file), "%s",
           strstr(sr_name, "v79") ? "flow_v79.bin" : "flow.bin");
  session_t fl;
  memset(&fl, 0, sizeof(fl));
  char* fl_path = path_join(g_opt.models_dir, st.flow_file);
  if (session_open(&fl, fl_path, NULL) == 0) {
    st.flow_ok = 1;
    LOGI("daemon: Flow graph %s loaded (%s)", fl.graph_name, st.flow_file);
  } else {
    LOGE("daemon: Flow model %s failed to load (SR still available)", fl_path);
    memset(&fl, 0, sizeof(fl));
  }
  free(fl_path);

  char ready = 'R';
  ssize_t wn = write(rp[1], &ready, 1);
  (void)wn;
  close(rp[1]);

  for (;;) {
    int c = accept(srv, NULL, NULL);
    if (c < 0) { if (errno == EINTR) continue; break; }
    char line[1200] = {0};
    ssize_t r = recv(c, line, sizeof(line) - 1, 0);
    char resp[256] = "err\n";
    int quit = 0;
    if (r <= 0) {
      snprintf(resp, sizeof(resp), "err empty\n");
    } else if (strncmp(line, "stop", 4) == 0 && (line[4] == 0 || line[4] == '\n' || line[4] == ' ')) {
      snprintf(resp, sizeof(resp), "stopping\n");
      quit = 1;
    } else if (strncmp(line, "stats", 5) == 0) {
      snprintf(resp, sizeof(resp),
               "ok sr_loaded=%d flow_loaded=%d sr_ms=%.3f flow_ms=%.3f sr_count=%d flow_count=%d "
               "sr_rtt_ms=%.3f flow_rtt_ms=%.3f flow_model=%s\n",
               st.sr_ok, st.flow_ok, st.sr_ms, st.flow_ms, st.sr_count, st.flow_count,
               st.sr_rtt_ms, st.flow_rtt_ms, st.flow_file);
    } else if (strncmp(line, "sr ", 3) == 0) {
      char in_path[512] = {0}, out_path[512] = {0};
      if (sscanf(line + 3, "%511s %511s", in_path, out_path) == 2) {
        double ms = 0.0;
        int rc = run_one(&sr, in_path, out_path, &ms);
        if (rc == 0) {
          st.sr_ms = ms; st.sr_count++;
          snprintf(resp, sizeof(resp), "ok %.3f\n", ms);
        } else {
          snprintf(resp, sizeof(resp), "err sr_failed code=%d\n", rc);
        }
      } else {
        snprintf(resp, sizeof(resp), "err bad_args\n");
      }
    } else if (strncmp(line, "flow ", 5) == 0) {
      if (!st.flow_ok) {
        snprintf(resp, sizeof(resp), "err no_flow_model\n");
      } else {
        char in_path[512] = {0}, out_path[512] = {0};
        if (sscanf(line + 5, "%511s %511s", in_path, out_path) == 2) {
          double ms = 0.0;
          int rc = run_one(&fl, in_path, out_path, &ms);
          if (rc == 0) {
            st.flow_ms = ms; st.flow_count++;
            snprintf(resp, sizeof(resp), "ok %.3f\n", ms);
          } else {
            snprintf(resp, sizeof(resp), "err flow_failed code=%d\n", rc);
          }
        } else {
          snprintf(resp, sizeof(resp), "err bad_args\n");
        }
      }
    } else {
      snprintf(resp, sizeof(resp), "err unknown_cmd\n");
    }
    ssize_t sn = send(c, resp, strlen(resp), 0);
    (void)sn;
    close(c);
    if (quit) break;
  }
  close(srv);
  unlink(sock_path);
  char pf[512];
  pid_file_path(pf, sizeof(pf), package);
  unlink(pf);
  if (st.flow_ok) session_free(&fl);
  session_free(&sr);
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

static int cmd_status(void) {
  const char* pkg = g_opt.model ? g_opt.model : "default";
  (void)pkg;
  printf("runtime_dir: %s\n", runtime_dir());
  printf("lib_dir: %s\n", default_lib_dir());
  printf("models_dir: %s\n", g_opt.models_dir ? g_opt.models_dir : "(unset)");
  /* probe pid files */
  printf("probe: run `qnn_runner probe` for HTP reachability\n");
  return 0;
}

static void usage(void) {
  printf(
      "qnn_runner <command> [options]\n"
      "  probe [package]      check QNN libs + HTP + model availability\n"
      "  start <package>      daemonize, load SR+Flow in the child, serve IPC on the socket\n"
      "                       commands: sr <in.raw> <out.raw> | flow <in.raw> <out.raw> | stats | stop\n"
      "  stop  <package>      idempotent stop, frees QNN context\n"
      "  status               print paths/state\n"
      "  run                  offline single-frame inference\n"
      "options:\n"
      "  --qnn-lib-dir <dir>  dir containing libQnnHtp.so / libQnnSystem.so\n"
      "  --models-dir <dir>   dir containing sr_x2.bin / flow.bin\n"
      "  --model <file>       context binary name or absolute path\n"
      "  --input <raw>        float32 raw input (NHWC by default)\n"
      "  --output <raw>       output raw path (float32 unless --out-fp16)\n"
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
  const char* package = NULL;

  for (int i = 2; i < argc; i++) {
    const char* a = argv[i];
    if (a[0] != '-' && !package) { package = a; continue; }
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
    else if (!strcmp(a, "--log") && i + 1 < argc) g_opt.log_level = strcmp(argv[++i], "info") == 0 ? 2 : 1;
    else if (!strcmp(a, "-h") || !strcmp(a, "--help")) { usage(); return 0; }
  }

  if (!strcmp(cmd, "probe")) return cmd_probe(package);
  if (!strcmp(cmd, "run")) return cmd_run();
  if (!strcmp(cmd, "start")) return cmd_start(package ? package : "default");
  if (!strcmp(cmd, "stop")) return cmd_stop(package ? package : "default");
  if (!strcmp(cmd, "status")) return cmd_status();
  usage();
  return 2;
}
