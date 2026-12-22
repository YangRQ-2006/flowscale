// htp_ext_shim.cpp - C shim over the QNN HTP NetRun backend-extensions interface
// (libQnnHtpNetRunExtensions.so: createBackendInterface/IBackend), so the C
// runner can load an extensions JSON (perf_profile, rpc_control_latency, ...) and
// obtain the QnnDevice_Config_t list (beforeCreateDevice) for QnnDevice_create.
//
// Compiled with the NDK clang++ (libc++), matching the ABI of the QNN libs.
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <dlfcn.h>
#include <string>

#include "IBackend.hpp"

using qnn::tools::netrun::IBackend;
typedef IBackend* (*create_fn_t)();
typedef void (*destroy_fn_t)(IBackend*);

struct HtpExt {
  void* lib;
  IBackend* iface;
  destroy_fn_t destroy;
  QnnDevice_Config_t** dev_configs;
  uint32_t dev_config_count;
};

extern "C" {

void* htp_ext_open(const char* so_path, void* backend_lib_handle, const char* json_path,
                   void* log_cb, int log_level) {
  void* lib = dlopen(so_path, RTLD_NOW | RTLD_LOCAL);
  if (!lib) { fprintf(stderr, "[htpext] dlopen %s: %s\n", so_path, dlerror()); return nullptr; }
  create_fn_t create = (create_fn_t)dlsym(lib, "createBackendInterface");
  destroy_fn_t destroy = (destroy_fn_t)dlsym(lib, "destroyBackendInterface");
  if (!create || !destroy) { fprintf(stderr, "[htpext] missing create/destroy symbols\n"); return nullptr; }
  IBackend* iface = create();
  if (!iface) { fprintf(stderr, "[htpext] createBackendInterface returned null\n"); return nullptr; }
  if (log_cb) {
    iface->setupLogging((QnnLog_Callback_t)log_cb, (QnnLog_Level_t)log_level);
  }
  if (!iface->initialize(backend_lib_handle)) {
    fprintf(stderr, "[htpext] initialize() failed\n"); destroy(iface); return nullptr;
  }
  if (!iface->loadConfig(std::string(json_path))) {
    fprintf(stderr, "[htpext] loadConfig(%s) failed\n", json_path); destroy(iface); return nullptr;
  }
  HtpExt* e = new HtpExt{lib, iface, destroy, nullptr, 0};
  return e;
}

// Returns pointer to the extensions' device config array (count in *count).
// The array stays owned by the extensions object (valid until htp_ext_close).
QnnDevice_Config_t** htp_ext_device_configs(void* handle, uint32_t soc_model, uint32_t* count) {
  HtpExt* e = (HtpExt*)handle;
  if (!e || !e->iface) return nullptr;
  e->dev_configs = nullptr;
  e->dev_config_count = 0;
  if (!e->iface->beforeCreateDevice(&e->dev_configs, &e->dev_config_count, soc_model)) {
    fprintf(stderr, "[htpext] beforeCreateDevice() failed\n");
    return nullptr;
  }
  if (count) *count = e->dev_config_count;
  return e->dev_configs;
}

void htp_ext_after_device(void* handle) {
  HtpExt* e = (HtpExt*)handle;
  if (e && e->iface) e->iface->afterCreateDevice();
}

void htp_ext_close(void* handle) {
  HtpExt* e = (HtpExt*)handle;
  if (!e) return;
  if (e->iface && e->destroy) e->destroy(e->iface);
  delete e;
}

}  // extern "C"
