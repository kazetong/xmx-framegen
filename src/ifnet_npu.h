#pragma once
// IFRNet NPU 推理（Intel NPU / OpenVINO C API）。
//
// 不静态链接 openvino_c.dll：运行时用 LoadLibraryExW 从 exe 旁 openvino\ 目录动态加载。
// 这样 DLL/模型缺失或 NPU 不可用时 Init() 返回 false、打日志，上层可以优雅回退 GPU ifnet
// （静态导入会在进程启动阶段就 0xc0000135 崩掉，无法回退）。
//
// 流网格是运行期参数（Init 的 width/height；由 vk_renderer 的 XMX_NPU_TIER 选档：
// 112x64 / 176x96 / 224x128，默认 224x128）。GPU ifnet 回退的 112×64 网格
// （vk_renderer.cpp 的 kIfrNW/kIfrNH）与这里无关 —— 两套网格解耦。
//
// 输入: img0 / img1，各 [3, NH, NW] f32 NCHW，raw RGB ∈ [0,1]
//       （与 GPU ifnet_prep 相同的双线性下采样：uv = (idx + 0.5)/NW,NH；不减 mean）
// 输出: out4，按模型 4 个输出顺序连续存放（float32，每平面 NH×NW 行主序）:
//       flow0 [2][NH][NW] | flow1 [2][NH][NW] | mask [1][NH][NW]（模型内已 sigmoid）| res [3][NH][NW]
//       flow 单位 = NW×NH 网格像素；写入 F 图前需乘 (src_w/NW, src_h/NH)。
#include <cstdint>

// legacy 112×64 常量：只给离线工具 tools/npu_selftest.cpp 用；运行时代码一律走
// IfnetNpu 的运行期网格 / vk_renderer 的 flow_nw_/flow_nh_，不要再引用这些常量。
constexpr int kIfnetNpuLegacyW = 112;
constexpr int kIfnetNpuLegacyH = 64;
constexpr int kIfnetNpuLegacyPlane = kIfnetNpuLegacyW * kIfnetNpuLegacyH;  // 7168
constexpr int kIfnetNpuLegacyInFloats = 3 * kIfnetNpuLegacyPlane;           // 21504（每张图）
constexpr int kIfnetNpuLegacyOutFloats = 8 * kIfnetNpuLegacyPlane;          // 57344

class IfnetNpu {
 public:
  IfnetNpu();
  ~IfnetNpu();
  IfnetNpu(const IfnetNpu&) = delete;
  IfnetNpu& operator=(const IfnetNpu&) = delete;

  // model_xml: IR .xml 路径；openvino_dir: 包含 openvino_c.dll 的目录。
  // width/height: NPU 流网格（输入 [3,H,W] / 输出 8 平面 H×W；in/out 必须同网格）。
  // 成功返回 true（内部完成 read_model → compile_model("NPU") → 创建 infer request → 预热推理）；
  // 失败打 [ifnet-npu] 日志并返回 false（保证可再次 Init / 析构安全）。
  bool Init(const wchar_t* model_xml, const wchar_t* openvino_dir, int width, int height);
  void Shutdown();

  // 同步推理（仅 bench/离线用；运行时走 InferBegin/InferEnd 异步流水线）：
  // img0/img1 为 [3,NH,NW] NCHW f32，out4 为 8*NH*NW 个 float。
  bool Infer(const float* img0, const float* img1, float* out4);

  // 异步推理（OPT_NPU_ASYNC）：Begin = 输入 memcpy + ov_infer_request_start_async；
  // End = ov_infer_request_wait + staging out → out4 memcpy。调用方可把 Begin 与 End 之间
  // 的时间用来做其它 CPU 工作（present / Grab / CB1 录制…），从而 overlap NPU 的 3.5ms。
  // 注意：输出张量固定绑定到内部 staging buffer（Init 时 set 一次），不再每次
  // set_output_tensor_by_index（10 槽轮转时那是 4 次调用 ≈1.5ms 的"输入 copy"假象）。
  bool InferBegin(const float* img0, const float* img1);
  bool InferEnd(float* out4);

  double last_infer_ms() const { return last_infer_ms_; }  // 同步: ov_infer 墙钟；异步: start→wait 墙钟
  double last_total_ms() const { return last_total_ms_; }  // Infer()/Begin→End 全调用
  double last_copy_ms() const { return last_copy_ms_; }    // 输入 memcpy（2×86KB）
  double last_wait_ms() const { return last_wait_ms_; }    // InferEnd 里 ov_infer_request_wait 阻塞
  double last_outcopy_ms() const { return last_outcopy_ms_; }  // InferEnd 里 staging→out4 memcpy
  const char* last_error() const { return last_error_; }
  int width() const { return w_; }       // 当前 NPU 流网格（Init 成功后有效）
  int height() const { return h_; }
  int plane() const { return w_ * h_; }
  int in_floats() const { return 3 * plane(); }   // 每张图
  int out_floats() const { return 8 * plane(); }  // flow0 2 + flow1 2 + mask 1 + res 3

 private:
  struct Impl;
  Impl* impl_ = nullptr;
  int w_ = 0;
  int h_ = 0;
  double last_infer_ms_ = 0.0;
  double last_total_ms_ = 0.0;
  double last_copy_ms_ = 0.0;
  double last_wait_ms_ = 0.0;
  double last_outcopy_ms_ = 0.0;
  char last_error_[256] = {};
};
