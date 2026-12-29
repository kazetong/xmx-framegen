// IFRNet NPU 推理实现（OpenVINO C API，运行时动态加载 openvino_c.dll）。
//
// 为什么动态加载而不是链接 openvino_c.dll 的导入库：
//   静态导入的 DLL 在进程启动阶段（main 之前）就会被加载器解析，缺 DLL 直接 0xc0000135，
//   没法做到“NPU 不可用 → 打日志 → 回退 GPU ifnet”。GetProcAddress 方式还能让运行时
//   留在 exe 旁的 openvino\ 子目录，而不必把 120MB DLL 散在 exe 根目录。
//
// API 用法与 tmp/npu-probe/mingw_capi_smoke.cpp 一致（已实测 MinGW g++ 16.2 可编可跑）。
#include "ifnet_npu.h"

#include "common.h"  // windows.h / Logf / NowSeconds

#include <openvino/c/openvino.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;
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

// OpenVINO C API 函数指针类型（与 openvino/c/*.h 的声明一致；x64 下 __cdecl 即默认）
using FnCoreCreate = ov_status_e (*)(ov_core_t**);
using FnCoreFree = void (*)(ov_core_t*);
using FnCoreReadModel = ov_status_e (*)(const ov_core_t*, const char*, const char*, ov_model_t**);
using FnCoreCompileModel = ov_status_e (*)(const ov_core_t*, const ov_model_t*, const char*, const size_t,
                                           ov_compiled_model_t**, ...);
using FnCompiledModelCreateInferRequest = ov_status_e (*)(const ov_compiled_model_t*, ov_infer_request_t**);
using FnCompiledModelFree = void (*)(ov_compiled_model_t*);
using FnSetInputTensorByIndex = ov_status_e (*)(ov_infer_request_t*, const size_t, const ov_tensor_t*);
using FnSetOutputTensorByIndex = ov_status_e (*)(ov_infer_request_t*, const size_t, const ov_tensor_t*);
using FnInfer = ov_status_e (*)(ov_infer_request_t*);
using FnStartAsync = ov_status_e (*)(ov_infer_request_t*);
using FnWait = ov_status_e (*)(ov_infer_request_t*);
using FnGetOutputTensorByIndex = ov_status_e (*)(const ov_infer_request_t*, const size_t, ov_tensor_t**);
using FnInferRequestFree = void (*)(ov_infer_request_t*);
using FnTensorCreateFromHostPtr = ov_status_e (*)(const ov_element_type_e, const ov_shape_t, void*, ov_tensor_t**);
using FnTensorData = ov_status_e (*)(const ov_tensor_t*, void**);
using FnTensorGetByteSize = ov_status_e (*)(const ov_tensor_t*, size_t*);
using FnTensorFree = void (*)(ov_tensor_t*);
using FnModelFree = void (*)(ov_model_t*);
using FnShapeCreate = ov_status_e (*)(const int64_t, const int64_t*, ov_shape_t*);
using FnShapeFree = ov_status_e (*)(ov_shape_t*);
using FnGetErrorInfo = const char* (*)(ov_status_e);
// [batch-a-3] CACHE_DIR 编译缓存。注意：ov_core_set_property 是可变参数（core, device, k, v, ..., NULL），
//   动态加载不能可靠调用变参；必须用非变参 ov_core_set_properties（core, device=NULL 全局, n, ov_property_t[]）。
using FnCoreSetProperties = ov_status_e (*)(const ov_core_t*, const char*, const size_t, const ov_property_t*);

template <typename T>
bool LoadSym(HMODULE h, const char* name, T* out) {
  FARPROC p = GetProcAddress(h, name);
  if (!p) {
    Logf("[ifnet-npu] openvino_c.dll 缺少符号: %s", name);
    return false;
  }
  *out = reinterpret_cast<T>(p);
  return true;
}

}  // namespace

struct IfnetNpu::Impl {
  // 本次 Init 的 NPU 流网格（运行期）：in = 2×[3,H,W]，out4 = 8 平面 H×W。
  int w = 0;
  int h = 0;
  int plane() const { return w * h; }
  int in_floats() const { return 3 * plane(); }
  int out_floats() const { return 8 * plane(); }
  size_t out_bytes(int k) const {
    static const int kOutC[4] = {2, 2, 1, 3};
    return static_cast<size_t>(kOutC[k]) * static_cast<size_t>(plane()) * sizeof(float);
  }

  // ---- 动态加载 ----
  HMODULE lib = nullptr;
  bool dll_dir_changed = false;
  std::wstring prev_dll_dir;

  FnCoreCreate core_create = nullptr;
  FnCoreFree core_free = nullptr;
  FnCoreReadModel core_read_model = nullptr;
  FnCoreCompileModel core_compile_model = nullptr;
  FnCoreSetProperties core_set_properties = nullptr;  // [batch-a-3] 可缺省
  FnCompiledModelCreateInferRequest cm_create_infer_request = nullptr;
  FnCompiledModelFree cm_free = nullptr;
  FnSetInputTensorByIndex set_input_tensor = nullptr;
  FnSetOutputTensorByIndex set_output_tensor = nullptr;
  FnInfer infer = nullptr;
  FnStartAsync start_async = nullptr;
  FnWait wait = nullptr;
  FnGetOutputTensorByIndex get_output_tensor = nullptr;
  FnInferRequestFree req_free = nullptr;
  FnTensorCreateFromHostPtr tensor_from_host = nullptr;
  FnTensorData tensor_data = nullptr;
  FnTensorGetByteSize tensor_byte_size = nullptr;
  FnTensorFree tensor_free = nullptr;
  FnModelFree model_free = nullptr;
  FnShapeCreate shape_create = nullptr;
  FnShapeFree shape_free = nullptr;
  FnGetErrorInfo error_info = nullptr;

  // ---- OpenVINO 对象 ----
  ov_core_t* core = nullptr;
  ov_model_t* model = nullptr;
  ov_compiled_model_t* cm = nullptr;
  ov_infer_request_t* req = nullptr;
  ov_tensor_t* in_tensor[2] = {nullptr, nullptr};
  ov_shape_t in_shape{};
  bool shape_valid = false;

  // 输出张量直接绑到调用方的 out4 指针（host-ptr 零拷贝）：省掉 get_output_tensor_by_index +
  // 4 次 memcpy 的 ~1.1 ms。按 out4 指针缓存（渲染器每槽一份 → 最多 10 份）。
  struct OutBind {
    float* ptr = nullptr;
    ov_tensor_t* t[4] = {nullptr, nullptr, nullptr, nullptr};
  };
  std::vector<OutBind> out_binds;
  OutBind* cur_out = nullptr;
  ov_shape_t out_shape[4]{};
  bool out_shape_valid[4] = {false, false, false, false};

  // ---- OPT_NPU_ASYNC：固定 staging 输出（零 per-call set_output_tensor）----
  // 输出张量在 Init 时一次性绑到 out_stage；每次 infer 后一次性 memcpy 到调用方 out4。
  // 旧路径（legacy Infer）用 out_binds 按 out4 指针切换；stage_bound=false 时下一次
  // InferBegin 会重新把输出张量绑回 staging。
  std::vector<float> out_stage;
  ov_tensor_t* out_stage_t[4] = {nullptr, nullptr, nullptr, nullptr};
  bool stage_bound = false;
  bool async_inflight = false;
  std::chrono::steady_clock::time_point async_t0{};

  // 输入常驻缓冲：2 × [3,H,W] f32 NCHW。tensor 直接引用这块内存（零拷贝给 OV）。
  std::vector<float> in_buf;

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
    // 防御：异步 infer 还在飞（异常路径/Shutdown）→ 先等完再释放 request/张量
    if (async_inflight && req && wait) {
      wait(req);
      async_inflight = false;
    }
    if (tensor_free) {
      for (ov_tensor_t*& t : in_tensor) {
        if (t) { tensor_free(t); t = nullptr; }
      }
      for (auto& b : out_binds) {
        for (ov_tensor_t*& t : b.t) {
          if (t) { tensor_free(t); t = nullptr; }
        }
      }
      for (ov_tensor_t*& t : out_stage_t) {
        if (t) { tensor_free(t); t = nullptr; }
      }
    }
    out_stage.clear();
    out_stage.shrink_to_fit();
    stage_bound = false;
    async_inflight = false;
    out_binds.clear();
    cur_out = nullptr;
    if (shape_free) {
      for (int k = 0; k < 4; ++k) {
        if (out_shape_valid[k]) {
          shape_free(&out_shape[k]);
          out_shape_valid[k] = false;
          out_shape[k] = {};
        }
      }
    }
    if (req && req_free) { req_free(req); }
    req = nullptr;
    if (cm && cm_free) { cm_free(cm); }
    cm = nullptr;
    if (model && model_free) { model_free(model); }
    model = nullptr;
    if (core && core_free) { core_free(core); }
    core = nullptr;
    if (shape_valid && shape_free) {
      shape_free(&in_shape);
      shape_valid = false;
      in_shape = {};
    }
    in_buf.clear();
    in_buf.shrink_to_fit();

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
    core_compile_model = nullptr;
    core_set_properties = nullptr;  // [batch-a-3]
    cm_create_infer_request = nullptr;
    cm_free = nullptr;
    set_input_tensor = nullptr;
    set_output_tensor = nullptr;
    infer = nullptr;
    start_async = nullptr;
    wait = nullptr;
    get_output_tensor = nullptr;
    req_free = nullptr;
    tensor_from_host = nullptr;
    tensor_data = nullptr;
    tensor_byte_size = nullptr;
    tensor_free = nullptr;
    model_free = nullptr;
    shape_create = nullptr;
    shape_free = nullptr;
    error_info = nullptr;
    compile_ms = 0.0;
    warmup_ms = 0.0;
  }

  // 一次同步推理 + 读 4 个输出张量到 out4（4 段紧邻，共 8*H*W float）。
  bool RunInfer(float* out4, double* infer_ms, double* out_ms, char* err, size_t errcap) {
    auto t0 = Clock::now();
    ov_status_e st = infer(req);
    const double ms = MsSince(t0);
    if (infer_ms) *infer_ms = ms;
    if (st != OK) {
      snprintf(err, errcap, "ov_infer_request_infer -> %d (%s)", (int)st, err_str(st));
      return false;
    }
    const auto t_out0 = Clock::now();
    size_t off = 0;
    char* dst = reinterpret_cast<char*>(out4);
    for (size_t i = 0; i < 4; ++i) {
      ov_tensor_t* o = nullptr;
      st = get_output_tensor(req, i, &o);
      if (st != OK || !o) {
        snprintf(err, errcap, "get_output_tensor_by_index(%zu) -> %d (%s)", i, (int)st, err_str(st));
        return false;
      }
      void* data = nullptr;
      size_t bs = 0;
      if (tensor_data(o, &data) != OK || !data || tensor_byte_size(o, &bs) != OK) {
        snprintf(err, errcap, "output[%zu] data/size 读取失败", i);
        tensor_free(o);
        return false;
      }
      if (bs != out_bytes((int)i)) {
        snprintf(err, errcap, "output[%zu] 字节数 %zu，期望 %zu", i, bs, out_bytes((int)i));
        tensor_free(o);
        return false;
      }
      std::memcpy(dst + off, data, bs);
      off += bs;
      tensor_free(o);
    }
    if (out_ms) *out_ms = MsSince(t_out0);
    return true;
  }

  // 把 out4 指针绑成 4 个 host-ptr 输出张量（按指针缓存，渲染器 10 槽 → 最多 10 份）。
  // 首次遇到某指针 / 切换指针时 set_output_tensor_by_index；infer 直接写入 out4，无需读回+拷贝。
  OutBind* BindOut(float* out4, char* err, size_t errcap) {
    // 输出张量即将绑到 out4（非 staging）→ 下一次 InferBegin 必须重新绑回 staging
    stage_bound = false;
    for (auto& b : out_binds) {
      if (b.ptr != out4) continue;
      if (cur_out != &b) {
        for (size_t k = 0; k < 4; ++k) {
          ov_status_e st = set_output_tensor(req, k, b.t[k]);
          if (st != OK) {
            snprintf(err, errcap, "set_output_tensor_by_index(%zu) -> %d (%s)", k, (int)st,
                     err_str(st));
            return nullptr;
          }
        }
        cur_out = &b;
      }
      return &b;
    }
    if (out_binds.capacity() < 16) out_binds.reserve(16);
    static const int kOff[4] = {0, 2, 4, 5};  // 平面偏移（× plane float）: flow0, flow1, mask, res
    OutBind b;
    b.ptr = out4;
    for (int k = 0; k < 4; ++k) {
      ov_status_e st =
          tensor_from_host(F32, out_shape[k], out4 + size_t(kOff[k]) * size_t(plane()), &b.t[k]);
      if (st != OK) {
        snprintf(err, errcap, "输出 tensor[%d] 创建失败: %d (%s)", k, (int)st, err_str(st));
        for (int j = 0; j < k; ++j) {
          if (b.t[j]) tensor_free(b.t[j]);
        }
        return nullptr;
      }
    }
    out_binds.push_back(b);
    OutBind* ob = &out_binds.back();
    for (size_t k = 0; k < 4; ++k) {
      ov_status_e st = set_output_tensor(req, k, ob->t[k]);
      if (st != OK) {
        snprintf(err, errcap, "set_output_tensor_by_index(%zu) -> %d (%s)", k, (int)st,
                 err_str(st));
        return nullptr;
      }
    }
    cur_out = ob;
    return ob;
  }
};

IfnetNpu::IfnetNpu() = default;

IfnetNpu::~IfnetNpu() {
  Shutdown();
  delete impl_;
  impl_ = nullptr;
}

void IfnetNpu::Shutdown() {
  if (impl_) {
    impl_->FreeRuntime();
    delete impl_;
    impl_ = nullptr;
  }
  w_ = 0;
  h_ = 0;
  last_infer_ms_ = 0.0;
}

bool IfnetNpu::Init(const wchar_t* model_xml, const wchar_t* openvino_dir, int width, int height) {
  Shutdown();
  last_error_[0] = 0;
  auto fail = [this](const char* fmt, auto... args) -> bool {
    char detail[192];
    snprintf(detail, sizeof(detail), fmt, args...);
    snprintf(last_error_, sizeof(last_error_), "%s", detail);
    Logf("[ifnet-npu] NPU 初始化失败: %s", detail);
    if (impl_) {
      impl_->FreeRuntime();
      delete impl_;
      impl_ = nullptr;
    }
    return false;
  };

  if (!model_xml || !*model_xml) return fail("模型路径为空");
  if (!openvino_dir || !*openvino_dir) return fail("openvino 目录为空");
  if (width <= 0 || height <= 0) return fail("NPU 流网格非法: %dx%d", width, height);
  std::wstring model_abs;
  {
    wchar_t buf[4096]{};
    const DWORD n = GetFullPathNameW(model_xml, 4096, buf, nullptr);
    model_abs = (n > 0 && n < 4096) ? std::wstring(buf) : std::wstring(model_xml);
  }
  if (!FileExistsW(model_abs)) return fail("模型不存在: %ls", model_abs.c_str());
  // LOAD_WITH_ALTERED_SEARCH_PATH 只对绝对路径生效（否则依赖 DLL 找不到 → err=126）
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

  // 让 OpenVINO 自己动态加载的 NPU plugin / compiler 也能在 openvino\ 里找到依赖 DLL
  // （相当于临时把 openvino 目录加进 DLL 搜索路径）；Shutdown 时恢复。
  {
    const DWORD need = GetDllDirectoryW(0, nullptr);
    if (need > 1) {
      I.prev_dll_dir.resize(need);
      if (GetDllDirectoryW(need, I.prev_dll_dir.data()) == 0) I.prev_dll_dir.clear();
    }
    if (SetDllDirectoryW(dir.c_str())) I.dll_dir_changed = true;
    else Logf("[ifnet-npu] SetDllDirectoryW(%ls) 失败: %lu", dir.c_str(), GetLastError());
  }

  I.lib = LoadLibraryExW(dll_path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
  if (!I.lib) {
    return fail("LoadLibrary %ls 失败: err=%lu", dll_path.c_str(), GetLastError());
  }

  bool sym_ok = true;
  sym_ok &= LoadSym(I.lib, "ov_core_create", &I.core_create);
  sym_ok &= LoadSym(I.lib, "ov_core_free", &I.core_free);
  sym_ok &= LoadSym(I.lib, "ov_core_read_model", &I.core_read_model);
  sym_ok &= LoadSym(I.lib, "ov_core_compile_model", &I.core_compile_model);
  sym_ok &= LoadSym(I.lib, "ov_compiled_model_create_infer_request", &I.cm_create_infer_request);
  sym_ok &= LoadSym(I.lib, "ov_compiled_model_free", &I.cm_free);
  sym_ok &= LoadSym(I.lib, "ov_infer_request_set_input_tensor_by_index", &I.set_input_tensor);
  sym_ok &= LoadSym(I.lib, "ov_infer_request_set_output_tensor_by_index", &I.set_output_tensor);
  sym_ok &= LoadSym(I.lib, "ov_infer_request_infer", &I.infer);
  // 可选符号（异步路径用；缺失时异步不可用、退回同步 Infer）
  LoadSym(I.lib, "ov_infer_request_start_async", &I.start_async);
  LoadSym(I.lib, "ov_infer_request_wait", &I.wait);
  // [batch-a-3] 可选符号：编译缓存（非变参版）
  LoadSym(I.lib, "ov_core_set_properties", &I.core_set_properties);
  sym_ok &= LoadSym(I.lib, "ov_infer_request_get_output_tensor_by_index", &I.get_output_tensor);
  sym_ok &= LoadSym(I.lib, "ov_infer_request_free", &I.req_free);
  sym_ok &= LoadSym(I.lib, "ov_tensor_create_from_host_ptr", &I.tensor_from_host);
  sym_ok &= LoadSym(I.lib, "ov_tensor_data", &I.tensor_data);
  sym_ok &= LoadSym(I.lib, "ov_tensor_get_byte_size", &I.tensor_byte_size);
  sym_ok &= LoadSym(I.lib, "ov_tensor_free", &I.tensor_free);
  sym_ok &= LoadSym(I.lib, "ov_model_free", &I.model_free);
  sym_ok &= LoadSym(I.lib, "ov_shape_create", &I.shape_create);
  sym_ok &= LoadSym(I.lib, "ov_shape_free", &I.shape_free);
  // 可选符号：错误描述
  LoadSym(I.lib, "ov_get_error_info", &I.error_info);
  if (!sym_ok) return fail("openvino_c.dll 符号不完整");
  Logf("[ifnet-npu] openvino_c.dll 已加载: %ls", dll_path.c_str());

  // ---- read_model（IR：xml + 同目录同名 bin）----
  ov_status_e st = I.core_create(&I.core);
  if (st != OK) return fail("ov_core_create -> %d (%s)", (int)st, I.err_str(st));
  {
    const std::string xml_u8 = W2U8(model_abs.c_str());
    auto t0 = Clock::now();
    st = I.core_read_model(I.core, xml_u8.c_str(), nullptr, &I.model);
    if (st != OK) return fail("ov_core_read_model -> %d (%s)", (int)st, I.err_str(st));
    Logf("[ifnet-npu] IR 已读入: %s (%.2f ms)", xml_u8.c_str(), MsSince(t0));
  }

  // ---- compile_model("NPU") ----
  // [batch-a-3] OpenVINO 编译缓存 → <模型目录>\ov-cache（随 release 一起走）。键=(模型,OV版,驱动版)
  //   由 OV 内部管理；首次仍全编译，之后启动/resize/切窗的重复 compile 命中缓存（预期 1.5–1.8s→~0.2–0.5s）。
  //   NPU 驱动大版本升级后若行为异常：删除该目录即回到全编译（缓存失效由 OV 自检兜底）。
  bool cache_on = false;
  if (I.core_set_properties) {
    const size_t slash = model_abs.find_last_of(L"\\/");
    const std::wstring cache_dir =
        (slash == std::wstring::npos ? model_abs : model_abs.substr(0, slash)) + L"\\ov-cache";
    if (CreateDirectoryW(cache_dir.c_str(), nullptr) || GetLastError() == ERROR_ALREADY_EXISTS) {
      const std::string cache_u8 = W2U8(cache_dir.c_str());
      const ov_property_t prop{"CACHE_DIR", cache_u8.c_str()};
      if (I.core_set_properties(I.core, nullptr, 1, &prop) == OK) {
        cache_on = true;
        Logf("[ifnet-npu] OV CACHE_DIR=%s", cache_u8.c_str());
      } else {
        Logf("[ifnet-npu] ov_core_set_properties(CACHE_DIR) 失败 → 无缓存编译（不影响正确性）");
      }
    }
  }
  {
    const auto t0 = Clock::now();
    st = I.core_compile_model(I.core, I.model, "NPU", 0, &I.cm);
    I.compile_ms = MsSince(t0);
    if (st != OK) {
      return fail("ov_core_compile_model(NPU) -> %d (%s)，NPU 不可用或驱动缺失", (int)st,
                  I.err_str(st));
    }
    Logf("[ifnet-npu] compile_model(\"NPU\") 完成: %.2f s（cache=%s）", I.compile_ms / 1000.0,
         cache_on ? "on" : "off");
  }

  st = I.cm_create_infer_request(I.cm, &I.req);
  if (st != OK) return fail("create_infer_request -> %d (%s)", (int)st, I.err_str(st));

  // ---- 输入 tensor（引用常驻 host 缓冲，零拷贝交给 OV）----
  const int64_t dims[4] = {1, 3, I.h, I.w};
  st = I.shape_create(4, dims, &I.in_shape);
  if (st != OK) return fail("ov_shape_create -> %d (%s)", (int)st, I.err_str(st));
  I.shape_valid = true;
  I.in_buf.assign(size_t(2) * size_t(I.in_floats()), 0.5f);
  for (int k = 0; k < 2; ++k) {
    st = I.tensor_from_host(F32, I.in_shape, I.in_buf.data() + size_t(k) * size_t(I.in_floats()),
                            &I.in_tensor[k]);
    if (st != OK) return fail("ov_tensor_create_from_host_ptr(%d) -> %d (%s)", k, (int)st, I.err_str(st));
    st = I.set_input_tensor(I.req, size_t(k), I.in_tensor[k]);
    if (st != OK) return fail("set_input_tensor_by_index(%d) -> %d (%s)", k, (int)st, I.err_str(st));
  }

  // ---- 输出形状：flow0[1,2,H,W] flow1[1,2,H,W] mask[1,1,H,W] res[1,3,H,W] ----
  {
    static const int64_t kOutC[4] = {2, 2, 1, 3};
    for (int k = 0; k < 4; ++k) {
      const int64_t od[4] = {1, kOutC[k], I.h, I.w};
      st = I.shape_create(4, od, &I.out_shape[k]);
      if (st != OK) return fail("ov_shape_create(out %d) -> %d (%s)", k, (int)st, I.err_str(st));
      I.out_shape_valid[k] = true;
    }
  }

  // ---- OPT_NPU_ASYNC：输出张量一次性绑定到 staging buffer ----
  // （旧路径每次槽轮转都 set_output_tensor_by_index ×4 ≈1.5ms；这里只在 Init set 一次，
  //   每次 infer 后 staging→out4 一次 memcpy ≈0.02ms。）
  {
    I.out_stage.assign(size_t(I.out_floats()), 0.0f);
    static const int kOff[4] = {0, 2, 4, 5};
    for (int k = 0; k < 4; ++k) {
      st = I.tensor_from_host(F32, I.out_shape[k],
                              I.out_stage.data() + size_t(kOff[k]) * size_t(I.plane()),
                              &I.out_stage_t[k]);
      if (st != OK) return fail("输出 staging tensor[%d] 创建失败: %d (%s)", k, (int)st, I.err_str(st));
      st = I.set_output_tensor(I.req, size_t(k), I.out_stage_t[k]);
      if (st != OK) return fail("set_output_tensor_by_index(staging %d) -> %d (%s)", k, (int)st,
                                I.err_str(st));
    }
    I.stage_bound = true;
  }

  // ---- 预热（首次推理 ~6-7ms 含权重加载；之后 2-3ms）并校验 4 个输出字节数 ----
  {
    std::vector<float> out4(size_t(I.out_floats()), 0.0f);
    char err[160] = {};
    const auto t0 = Clock::now();
    if (!I.RunInfer(out4.data(), nullptr, nullptr, err, sizeof(err))) {
      return fail("预热推理失败: %s", err);
    }
    I.warmup_ms = MsSince(t0);
    // 第二次让 NPU 权重/缓存稳定（结果丢弃）
    if (!I.RunInfer(out4.data(), nullptr, nullptr, err, sizeof(err))) {
      return fail("二次预热推理失败: %s", err);
    }
    Logf("[ifnet-npu] 预热完成: 首推 %.2f ms（含权重加载）", I.warmup_ms);
  }

  Logf("[ifnet-npu] NPU 就绪: out4 = flow0[2]+flow1[2]+mask[1]+res[3] @ %dx%d f32（%zu B/次）",
       I.w, I.h, size_t(I.out_floats()) * sizeof(float));
  return true;
}

bool IfnetNpu::Infer(const float* img0, const float* img1, float* out4) {
  if (!impl_ || !impl_->req || !img0 || !img1 || !out4) {
    snprintf(last_error_, sizeof(last_error_), "IfnetNpu 未初始化");
    return false;
  }
  const auto t_call0 = Clock::now();
  Impl& I = *impl_;
  if (!I.cur_out || I.cur_out->ptr != out4) {
    char berr[200] = {};
    if (!I.BindOut(out4, berr, sizeof(berr))) {
      snprintf(last_error_, sizeof(last_error_), "%s", berr);
      last_infer_ms_ = last_total_ms_ = 0.0;
      return false;
    }
  }
  std::memcpy(I.in_buf.data(), img0, sizeof(float) * size_t(I.in_floats()));
  std::memcpy(I.in_buf.data() + size_t(I.in_floats()), img1,
              sizeof(float) * size_t(I.in_floats()));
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
  last_total_ms_ = MsSince(t_call0);
  return true;
}

bool IfnetNpu::InferBegin(const float* img0, const float* img1) {
  if (!impl_ || !impl_->req || !img0 || !img1 || !impl_->start_async || !impl_->wait) {
    snprintf(last_error_, sizeof(last_error_), "IfnetNpu 未初始化（或 openvino 缺 async 符号）");
    return false;
  }
  Impl& I = *impl_;
  const auto t_call0 = Clock::now();
  if (I.async_inflight) {  // 防御：上一次 Begin 后没 End → 先收掉
    I.wait(I.req);
    I.async_inflight = false;
  }
  if (!I.stage_bound) {
    // 旧路径 Infer() 可能把输出张量改绑到某个 out4 指针了 → 重新绑回 staging（仅切换时一次）
    for (size_t k = 0; k < 4; ++k) {
      const ov_status_e st = I.set_output_tensor(I.req, k, I.out_stage_t[k]);
      if (st != OK) {
        snprintf(last_error_, sizeof(last_error_), "set_output_tensor_by_index(staging %zu) -> %d (%s)",
                 k, (int)st, I.err_str(st));
        return false;
      }
    }
    I.stage_bound = true;
    I.cur_out = nullptr;  // 旧 Infer 的 BindOut 缓存指针失效：下一次 legacy Infer 必须重绑
  }
  std::memcpy(I.in_buf.data(), img0, sizeof(float) * size_t(I.in_floats()));
  std::memcpy(I.in_buf.data() + size_t(I.in_floats()), img1,
              sizeof(float) * size_t(I.in_floats()));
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

bool IfnetNpu::InferEnd(float* out4) {
  if (!impl_ || !impl_->req || !out4) {
    snprintf(last_error_, sizeof(last_error_), "IfnetNpu 未初始化");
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
  last_infer_ms_ = MsSince(I.async_t0);  // start_async → wait 返回（含被 overlap 的时间）
  I.async_inflight = false;
  if (st != OK) {
    snprintf(last_error_, sizeof(last_error_), "ov_infer_request_wait -> %d (%s)", (int)st,
             I.err_str(st));
    return false;
  }
  const auto t1 = Clock::now();
  std::memcpy(out4, I.out_stage.data(), sizeof(float) * size_t(I.out_floats()));
  last_outcopy_ms_ = MsSince(t1);
  last_total_ms_ = last_infer_ms_ + last_copy_ms_ + last_outcopy_ms_;
  return true;
}
