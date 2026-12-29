// RIFE flow+mask GPU / NPU 推理实现（OpenVINO 2026.5.1 C API，运行时动态加载 openvino_c.dll）。
//
// 与 ifnet_npu.cpp 同样的思路：不静态链接 openvino_c.dll；从 exe 旁 openvino\ 目录加载，
// 失败时打 [rife-gpu]/[rife-npu] 日志并返回 false，上层回退 NPU IFRNet（或 GPU ifnet / 块匹配）。
// 设备由 Init(..., device) 选："GPU"（288×160, f16）| "NPU"（128×256, f16 + NPU_TURBO +
// optimization-level=2 performance-hint-override=latency）。两条路径的 C API 调用完全相同，
// 只是 compile 的 device 名/属性、模型网格、缓存目录和日志 tag 不同。
#include "rife_gpu.h"

#include "common.h"

#include <openvino/c/openvino.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;
// 日志前缀由 Init 的 device 决定（"GPU"→[rife-gpu]，"NPU"→[rife-npu]）。同一进程只有一个
// RifeGpu 实例，成功 Init 之后这个 tag 在本次生命周期里不会变。
const char* g_rife_log_tag = "[rife-gpu]";
inline double MsSince(Clock::time_point t0) {
  return std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
}

std::string W2U8(const wchar_t* w) {
  if (!w || !*w) return std::string();
  const int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
  if (n <= 1) return std::string();
  std::string s(static_cast<size_t>(n - 1), '\0');
  WideCharToMultiByte(CP_UTF8, 0, w, -1, s.data(), n, nullptr, nullptr);
  return s;
}

bool FileExistsW(const std::wstring& p) {
  const DWORD a = GetFileAttributesW(p.c_str());
  return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

using FnCoreCreate = ov_status_e (*)(ov_core_t**);
using FnCoreFree = void (*)(ov_core_t*);
using FnCoreReadModel = ov_status_e (*)(const ov_core_t*, const char*, const char*, ov_model_t**);
using FnCoreCompileModelProps = ov_status_e (*)(const ov_core_t*, const ov_model_t*, const char*,
                                                const size_t, const ov_property_t*,
                                                ov_compiled_model_t**);
using FnCoreSetProperties = ov_status_e (*)(const ov_core_t*, const char*, const size_t,
                                           const ov_property_t*);
using FnCompiledModelCreateInferRequest = ov_status_e (*)(const ov_compiled_model_t*,
                                                           ov_infer_request_t**);
using FnCompiledModelFree = void (*)(ov_compiled_model_t*);
using FnSetInputTensorByIndex = ov_status_e (*)(ov_infer_request_t*, const size_t, const ov_tensor_t*);
using FnSetOutputTensorByIndex = ov_status_e (*)(ov_infer_request_t*, const size_t, const ov_tensor_t*);
using FnInfer = ov_status_e (*)(ov_infer_request_t*);
using FnStartAsync = ov_status_e (*)(ov_infer_request_t*);
using FnWait = ov_status_e (*)(ov_infer_request_t*);
using FnInferRequestFree = void (*)(ov_infer_request_t*);
using FnTensorCreateFromHostPtr = ov_status_e (*)(const ov_element_type_e, const ov_shape_t, void*,
                                                   ov_tensor_t**);
using FnTensorFree = void (*)(ov_tensor_t*);
using FnModelFree = void (*)(ov_model_t*);
using FnShapeCreate = ov_status_e (*)(const int64_t, const int64_t*, ov_shape_t*);
using FnShapeFree = ov_status_e (*)(ov_shape_t*);
using FnGetErrorInfo = const char* (*)(ov_status_e);

template <typename T>
bool LoadSym(HMODULE h, const char* name, T* out) {
  FARPROC p = GetProcAddress(h, name);
  if (!p) {
    Logf("%s openvino_c.dll 缺少符号: %s", g_rife_log_tag, name);
    return false;
  }
  *out = reinterpret_cast<T>(p);
  return true;
}

}  // namespace

struct RifeGpu::Impl {
  int w = 0;
  int h = 0;
  int plane() const { return w * h; }

  HMODULE lib = nullptr;
  bool dll_dir_changed = false;
  std::wstring prev_dll_dir;

  FnCoreCreate core_create = nullptr;
  FnCoreFree core_free = nullptr;
  FnCoreReadModel core_read_model = nullptr;
  FnCoreCompileModelProps core_compile_props = nullptr;
  FnCoreSetProperties core_set_properties = nullptr;
  FnCompiledModelCreateInferRequest cm_create_infer_request = nullptr;
  FnCompiledModelFree cm_free = nullptr;
  FnSetInputTensorByIndex set_input_tensor = nullptr;
  FnSetOutputTensorByIndex set_output_tensor = nullptr;
  FnInfer infer = nullptr;
  FnStartAsync start_async = nullptr;
  FnWait wait = nullptr;
  FnInferRequestFree req_free = nullptr;
  FnTensorCreateFromHostPtr tensor_from_host = nullptr;
  FnTensorFree tensor_free = nullptr;
  FnModelFree model_free = nullptr;
  FnShapeCreate shape_create = nullptr;
  FnShapeFree shape_free = nullptr;
  FnGetErrorInfo error_info = nullptr;

  ov_core_t* core = nullptr;
  ov_model_t* model = nullptr;
  ov_compiled_model_t* cm = nullptr;
  ov_infer_request_t* req = nullptr;
  ov_tensor_t* in_tensor = nullptr;
  ov_tensor_t* out_tensor[2] = {nullptr, nullptr};
  ov_shape_t in_shape{};
  bool in_shape_valid = false;
  ov_shape_t out_shape[2]{};
  bool out_shape_valid[2] = {false, false};

  // 输入常驻缓冲：[1,7,H,W] f32。t 平面（第 6 平面）初始化时为 0.5，之后不再动。
  std::vector<float> in_buf;
  // 输出 staging：flow [1,4,H,W] 占前 4 平面，mask [1,1,H,W] 占第 5 平面。
  std::vector<float> out_stage;
  ov_tensor_t* in_stage_t = nullptr;
  ov_tensor_t* out_stage_t[2] = {nullptr, nullptr};

  bool async_inflight = false;
  Clock::time_point async_t0{};
  double compile_ms = 0.0;
  double warmup_ms = 0.0;

  const char* err_str(ov_status_e st) const {
    if (error_info) {
      const char* s = error_info(st);
      if (s && *s) return s;
    }
    return "unknown";
  }

  void FreeRuntime() {
    if (async_inflight && req && wait) {
      wait(req);
      async_inflight = false;
    }
    if (tensor_free) {
      for (ov_tensor_t*& t : out_stage_t) {
        if (t) { tensor_free(t); t = nullptr; }
      }
      for (ov_tensor_t*& t : out_tensor) {
        if (t) { tensor_free(t); t = nullptr; }
      }
      if (in_stage_t) { tensor_free(in_stage_t); in_stage_t = nullptr; }
      if (in_tensor) { tensor_free(in_tensor); in_tensor = nullptr; }
    }
    out_stage.clear();
    out_stage.shrink_to_fit();
    in_buf.clear();
    in_buf.shrink_to_fit();
    async_inflight = false;
    if (shape_free) {
      for (int k = 0; k < 2; ++k) {
        if (out_shape_valid[k]) {
          shape_free(&out_shape[k]);
          out_shape_valid[k] = false;
          out_shape[k] = {};
        }
      }
      if (in_shape_valid) {
        shape_free(&in_shape);
        in_shape_valid = false;
        in_shape = {};
      }
    }
    if (req && req_free) req_free(req);
    req = nullptr;
    if (cm && cm_free) cm_free(cm);
    cm = nullptr;
    if (model && model_free) model_free(model);
    model = nullptr;
    if (core && core_free) core_free(core);
    core = nullptr;
    if (lib) {
      FreeLibrary(lib);
      lib = nullptr;
    }
    if (dll_dir_changed) {
      SetDllDirectoryW(prev_dll_dir.empty() ? nullptr : prev_dll_dir.c_str());
      dll_dir_changed = false;
      prev_dll_dir.clear();
    }
    core_create = nullptr;
    core_free = nullptr;
    core_read_model = nullptr;
    core_compile_props = nullptr;
    core_set_properties = nullptr;
    cm_create_infer_request = nullptr;
    cm_free = nullptr;
    set_input_tensor = nullptr;
    set_output_tensor = nullptr;
    infer = nullptr;
    start_async = nullptr;
    wait = nullptr;
    req_free = nullptr;
    tensor_from_host = nullptr;
    tensor_free = nullptr;
    model_free = nullptr;
    shape_create = nullptr;
    shape_free = nullptr;
    error_info = nullptr;
    compile_ms = 0.0;
    warmup_ms = 0.0;
  }
};

RifeGpu::RifeGpu() = default;

RifeGpu::~RifeGpu() {
  Shutdown();
  delete impl_;
  impl_ = nullptr;
}

void RifeGpu::Shutdown() {
  if (impl_) {
    impl_->FreeRuntime();
    delete impl_;
    impl_ = nullptr;
  }
  w_ = 0;
  h_ = 0;
  last_infer_ms_ = last_total_ms_ = last_copy_ms_ = last_wait_ms_ = last_outcopy_ms_ = 0.0;
  compile_ms_ = 0.0;
  warmup_ms_ = 0.0;
  npu_ = false;
}

bool RifeGpu::Init(const wchar_t* model_xml, const wchar_t* openvino_dir, int width, int height,
                   const char* device) {
  Shutdown();
  last_error_[0] = 0;
  const bool is_npu = device && std::strcmp(device, "NPU") == 0;
  g_rife_log_tag = is_npu ? "[rife-npu]" : "[rife-gpu]";
  npu_ = is_npu;
  auto fail = [this](const char* fmt, auto... args) -> bool {
    char detail[224];
    snprintf(detail, sizeof(detail), fmt, args...);
    snprintf(last_error_, sizeof(last_error_), "%s", detail);
    Logf("%s 初始化失败: %s", g_rife_log_tag, detail);
    npu_ = false;
    if (impl_) {
      impl_->FreeRuntime();
      delete impl_;
      impl_ = nullptr;
    }
    return false;
  };

  if (device && *device && std::strcmp(device, "GPU") != 0 && std::strcmp(device, "NPU") != 0)
    return fail("未知 device=\"%s\"（支持 GPU|NPU）", device);
  if (!model_xml || !*model_xml) return fail("模型路径为空");
  if (!openvino_dir || !*openvino_dir) return fail("openvino 目录为空");
  if (width <= 0 || height <= 0) return fail("工作网格非法: %dx%d", width, height);
  std::wstring model_abs;
  {
    wchar_t buf[4096]{};
    const DWORD n = GetFullPathNameW(model_xml, 4096, buf, nullptr);
    model_abs = (n > 0 && n < 4096) ? std::wstring(buf) : std::wstring(model_xml);
  }
  if (!FileExistsW(model_abs)) return fail("模型不存在: %ls", model_abs.c_str());
  std::wstring dir;
  {
    wchar_t buf[4096]{};
    const DWORD n = GetFullPathNameW(openvino_dir, 4096, buf, nullptr);
    dir = (n > 0 && n < 4096) ? std::wstring(buf) : std::wstring(openvino_dir);
  }
  const std::wstring dll_path = dir + L"\\openvino_c.dll";
  if (!FileExistsW(dll_path)) return fail("运行时不存在: %ls", dll_path.c_str());

  impl_ = new Impl();
  Impl& I = *impl_;
  I.w = width;
  I.h = height;
  w_ = width;
  h_ = height;

  {
    const DWORD need = GetDllDirectoryW(0, nullptr);
    if (need > 1) {
      I.prev_dll_dir.resize(need);
      if (GetDllDirectoryW(need, I.prev_dll_dir.data()) == 0) I.prev_dll_dir.clear();
    }
    if (SetDllDirectoryW(dir.c_str())) I.dll_dir_changed = true;
    else Logf("%s SetDllDirectoryW(%ls) 失败: %lu", g_rife_log_tag, dir.c_str(), GetLastError());
  }

  I.lib = LoadLibraryExW(dll_path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
  if (!I.lib) return fail("LoadLibrary %ls 失败: err=%lu", dll_path.c_str(), GetLastError());

  bool sym_ok = true;
  sym_ok &= LoadSym(I.lib, "ov_core_create", &I.core_create);
  sym_ok &= LoadSym(I.lib, "ov_core_free", &I.core_free);
  sym_ok &= LoadSym(I.lib, "ov_core_read_model", &I.core_read_model);
  sym_ok &= LoadSym(I.lib, "ov_core_compile_model_props", &I.core_compile_props);
  sym_ok &= LoadSym(I.lib, "ov_compiled_model_create_infer_request", &I.cm_create_infer_request);
  sym_ok &= LoadSym(I.lib, "ov_compiled_model_free", &I.cm_free);
  sym_ok &= LoadSym(I.lib, "ov_infer_request_set_input_tensor_by_index", &I.set_input_tensor);
  sym_ok &= LoadSym(I.lib, "ov_infer_request_set_output_tensor_by_index", &I.set_output_tensor);
  sym_ok &= LoadSym(I.lib, "ov_infer_request_infer", &I.infer);
  sym_ok &= LoadSym(I.lib, "ov_infer_request_start_async", &I.start_async);
  sym_ok &= LoadSym(I.lib, "ov_infer_request_wait", &I.wait);
  sym_ok &= LoadSym(I.lib, "ov_infer_request_free", &I.req_free);
  sym_ok &= LoadSym(I.lib, "ov_tensor_create_from_host_ptr", &I.tensor_from_host);
  sym_ok &= LoadSym(I.lib, "ov_tensor_free", &I.tensor_free);
  sym_ok &= LoadSym(I.lib, "ov_model_free", &I.model_free);
  sym_ok &= LoadSym(I.lib, "ov_shape_create", &I.shape_create);
  sym_ok &= LoadSym(I.lib, "ov_shape_free", &I.shape_free);
  LoadSym(I.lib, "ov_core_set_properties", &I.core_set_properties);  // 可选（CACHE_DIR）
  LoadSym(I.lib, "ov_get_error_info", &I.error_info);                // 可选（错误描述）
  if (!sym_ok) return fail("openvino_c.dll 符号不完整（需要 2026.5.1 的 ov_core_compile_model_props）");
  Logf("%s openvino_c.dll 已加载: %ls", g_rife_log_tag, dll_path.c_str());

  ov_status_e st = I.core_create(&I.core);
  if (st != OK) return fail("ov_core_create -> %d (%s)", (int)st, I.err_str(st));
  {
    const std::string xml_u8 = W2U8(model_abs.c_str());
    const auto t0 = Clock::now();
    st = I.core_read_model(I.core, xml_u8.c_str(), nullptr, &I.model);
    if (st != OK) return fail("ov_core_read_model -> %d (%s)", (int)st, I.err_str(st));
    Logf("%s IR 已读入: %s (%.2f ms)", g_rife_log_tag, xml_u8.c_str(), MsSince(t0));
  }

  // 编译缓存：GPU=<模型目录>\ov-cache，NPU=<模型目录>\ov-cache-npu（与 NPU IFRNet 的
  // weights\npu\ov-cache 及 GPU f16 blob 分开；config/device 不同，blob 也不通用）
  bool cache_on = false;
  if (I.core_set_properties) {
    const size_t slash = model_abs.find_last_of(L"\\/");
    const std::wstring cache_dir =
        (slash == std::wstring::npos ? model_abs : model_abs.substr(0, slash)) +
        (is_npu ? L"\\ov-cache-npu" : L"\\ov-cache");
    if (CreateDirectoryW(cache_dir.c_str(), nullptr) || GetLastError() == ERROR_ALREADY_EXISTS) {
      const std::string cache_u8 = W2U8(cache_dir.c_str());
      const ov_property_t prop{"CACHE_DIR", cache_u8.c_str()};
      if (I.core_set_properties(I.core, nullptr, 1, &prop) == OK) {
        cache_on = true;
        Logf("%s OV CACHE_DIR=%s", g_rife_log_tag, cache_u8.c_str());
      }
    }
  }
  {
    const auto t0 = Clock::now();
    if (is_npu) {
      // rife-npu-int8 报告：128×256 f16 唯一 ≤4 ms 的点 = NPU_TURBO=1 +
      // optimization-level=2 performance-hint-override=latency（3.43 ms / 30.23 dB）。
      // C API 的 ov_property_t value 是字符串 → bool 用 "YES"。
      const ov_property_t props[3] = {
          {"INFERENCE_PRECISION_HINT", "f16"},
          {"NPU_TURBO", "YES"},
          {"NPU_COMPILATION_MODE_PARAMS",
           "optimization-level=2 performance-hint-override=latency"},
      };
      st = I.core_compile_props(I.core, I.model, "NPU", 3, props, &I.cm);
    } else {
      const ov_property_t props[1] = {{"INFERENCE_PRECISION_HINT", "f16"}};
      st = I.core_compile_props(I.core, I.model, "GPU", 1, props, &I.cm);
    }
    I.compile_ms = MsSince(t0);
    compile_ms_ = I.compile_ms;
    if (st != OK) {
      return fail("ov_core_compile_model_props(%s) -> %d (%s)，%s 插件/驱动不可用",
                  is_npu ? "NPU, f16 + NPU_TURBO=YES + ol2 latency" : "GPU, f16", (int)st,
                  I.err_str(st), is_npu ? "NPU" : "GPU");
    }
    Logf("%s compile_model(\"%s\") 完成: %.2f s (cache=%s)", g_rife_log_tag,
         is_npu ? "NPU\", INFERENCE_PRECISION_HINT=f16 + NPU_TURBO=YES + "
                  "NPU_COMPILATION_MODE_PARAMS=optimization-level=2 performance-hint-override=latency"
                : "GPU\", INFERENCE_PRECISION_HINT=f16",
         I.compile_ms / 1000.0, cache_on ? "on" : "off");
  }

  st = I.cm_create_infer_request(I.cm, &I.req);
  if (st != OK) return fail("create_infer_request -> %d (%s)", (int)st, I.err_str(st));

  // ---- 输入 tensor：[1,7,H,W] f32，host-ptr 直指 in_buf（零拷贝交给 OV）----
  const int64_t din[4] = {1, 7, I.h, I.w};
  st = I.shape_create(4, din, &I.in_shape);
  if (st != OK) return fail("ov_shape_create(in) -> %d (%s)", (int)st, I.err_str(st));
  I.in_shape_valid = true;
  I.in_buf.assign(size_t(7) * size_t(I.plane()), 0.5f);  // 含 t 平面 = 0.5
  st = I.tensor_from_host(F32, I.in_shape, I.in_buf.data(), &I.in_stage_t);
  if (st != OK) return fail("ov_tensor_create_from_host_ptr(in) -> %d (%s)", (int)st, I.err_str(st));
  st = I.set_input_tensor(I.req, 0, I.in_stage_t);
  if (st != OK) return fail("set_input_tensor_by_index(0) -> %d (%s)", (int)st, I.err_str(st));

  // ---- 输出 staging：out0 flow [1,4,H,W] @0，out1 mask [1,1,H,W] @4*plane ----
  I.out_stage.assign(size_t(5) * size_t(I.plane()), 0.0f);
  {
    static const int64_t kOutC[2] = {4, 1};
    static const int kOff[2] = {0, 4};
    for (int k = 0; k < 2; ++k) {
      const int64_t od[4] = {1, kOutC[k], I.h, I.w};
      st = I.shape_create(4, od, &I.out_shape[k]);
      if (st != OK) return fail("ov_shape_create(out %d) -> %d (%s)", k, (int)st, I.err_str(st));
      I.out_shape_valid[k] = true;
      st = I.tensor_from_host(F32, I.out_shape[k],
                              I.out_stage.data() + size_t(kOff[k]) * size_t(I.plane()),
                              &I.out_stage_t[k]);
      if (st != OK) return fail("输出 staging tensor[%d] 创建失败: %d (%s)", k, (int)st, I.err_str(st));
      st = I.set_output_tensor(I.req, size_t(k), I.out_stage_t[k]);
      if (st != OK) return fail("set_output_tensor_by_index(%d) -> %d (%s)", k, (int)st, I.err_str(st));
    }
  }

  // ---- 预热（首次推理含权重上传）----
  {
    auto one = [&](double* ms) -> bool {
      const auto t0 = Clock::now();
      const ov_status_e s = I.infer(I.req);
      if (ms) *ms = MsSince(t0);
      if (s != OK) {
        char eb[128];
        snprintf(eb, sizeof(eb), "ov_infer_request_infer -> %d (%s)", (int)s, I.err_str(s));
        snprintf(last_error_, sizeof(last_error_), "%s", eb);
        return false;
      }
      return true;
    };
    double w1 = 0.0;
    if (!one(&w1)) return fail("预热推理失败: %s", last_error_);
    I.warmup_ms = w1;
    warmup_ms_ = w1;
    if (!one(nullptr)) return fail("二次预热推理失败: %s", last_error_);
    Logf("%s 预热完成: 首推 %.2f ms（含权重加载）", g_rife_log_tag, w1);
    // 输出统计（对全 0.5 输入）
    const size_t pl = size_t(I.plane());
    double meanAbs[4] = {0, 0, 0, 0};
    double mm = 0.0, mmin = 1e30, mmax = -1e30;
    for (size_t i = 0; i < pl; ++i) {
      for (int c = 0; c < 4; ++c) meanAbs[c] += std::abs(double(I.out_stage[size_t(c) * pl + i]));
      const double m = I.out_stage[size_t(4) * pl + i];
      mm += m;
      if (m < mmin) mmin = m;
      if (m > mmax) mmax = m;
    }
    for (int c = 0; c < 4; ++c) meanAbs[c] /= double(pl);
    Logf("%s 输出统计(t=.5 warmup): flow|x|=(%.4f %.4f %.4f %.4f) mask mean=%.4f range=[%.4f,%.4f]",
         g_rife_log_tag, meanAbs[0], meanAbs[1], meanAbs[2], meanAbs[3], mm / double(pl), mmin, mmax);
  }

  Logf("%s 就绪: device=%s in [1,7,%d,%d] f32 (img0 3 | img1 3 | t=0.5), out flow[1,4]+mask[1,1], "
       "compile %.2f s", g_rife_log_tag, is_npu ? "NPU" : "GPU", I.h, I.w, I.compile_ms / 1000.0);
  return true;
}

bool RifeGpu::Infer(const float* img0, const float* img1, float* out4) {
  if (!impl_ || !impl_->req || !img0 || !img1 || !out4) {
    snprintf(last_error_, sizeof(last_error_), "RifeGpu 未初始化");
    return false;
  }
  Impl& I = *impl_;
  const auto t_call0 = Clock::now();
  const size_t pl = size_t(I.plane());
  std::memcpy(I.in_buf.data(), img0, sizeof(float) * 3 * pl);
  std::memcpy(I.in_buf.data() + 3 * pl, img1, sizeof(float) * 3 * pl);
  const auto t0 = Clock::now();
  last_copy_ms_ = std::chrono::duration<double, std::milli>(t0 - t_call0).count();
  const ov_status_e st = I.infer(I.req);
  last_infer_ms_ = MsSince(t0);
  if (st != OK) {
    snprintf(last_error_, sizeof(last_error_), "ov_infer_request_infer -> %d (%s)", (int)st,
             I.err_str(st));
    last_total_ms_ = MsSince(t_call0);
    return false;
  }
  std::memcpy(out4, I.out_stage.data(), sizeof(float) * 5 * pl);
  last_total_ms_ = MsSince(t_call0);
  return true;
}

bool RifeGpu::InferBegin(const float* img0, const float* img1) {
  if (!impl_ || !impl_->req || !img0 || !img1) {
    snprintf(last_error_, sizeof(last_error_), "RifeGpu 未初始化");
    return false;
  }
  Impl& I = *impl_;
  const auto t_call0 = Clock::now();
  if (I.async_inflight) {
    I.wait(I.req);
    I.async_inflight = false;
  }
  const size_t pl = size_t(I.plane());
  std::memcpy(I.in_buf.data(), img0, sizeof(float) * 3 * pl);
  std::memcpy(I.in_buf.data() + 3 * pl, img1, sizeof(float) * 3 * pl);
  const auto t_copy_end = Clock::now();
  last_copy_ms_ = std::chrono::duration<double, std::milli>(t_copy_end - t_call0).count();
  I.async_t0 = Clock::now();
  const ov_status_e st = I.start_async(I.req);
  last_wait_ms_ = 0.0;
  last_outcopy_ms_ = 0.0;
  if (st != OK) {
    snprintf(last_error_, sizeof(last_error_), "ov_infer_request_start_async -> %d (%s)", (int)st,
             I.err_str(st));
    last_infer_ms_ = last_total_ms_ = 0.0;
    return false;
  }
  I.async_inflight = true;
  last_infer_ms_ = MsSince(I.async_t0);
  last_total_ms_ = last_infer_ms_ + last_copy_ms_;
  return true;
}

bool RifeGpu::InferEnd(float* out4) {
  if (!impl_ || !impl_->req || !out4) {
    snprintf(last_error_, sizeof(last_error_), "RifeGpu 未初始化");
    return false;
  }
  Impl& I = *impl_;
  if (!I.async_inflight) {
    snprintf(last_error_, sizeof(last_error_), "InferEnd: 没有在途的异步推理");
    return false;
  }
  const auto t0 = Clock::now();
  const ov_status_e st = I.wait(I.req);
  last_wait_ms_ = MsSince(t0);
  last_infer_ms_ = MsSince(I.async_t0);
  I.async_inflight = false;
  if (st != OK) {
    snprintf(last_error_, sizeof(last_error_), "ov_infer_request_wait -> %d (%s)", (int)st,
             I.err_str(st));
    return false;
  }
  const size_t pl = size_t(I.plane());
  const auto t1 = Clock::now();
  std::memcpy(out4, I.out_stage.data(), sizeof(float) * 5 * pl);
  last_outcopy_ms_ = MsSince(t1);
  last_total_ms_ = last_infer_ms_ + last_copy_ms_ + last_outcopy_ms_;
  return true;
}
