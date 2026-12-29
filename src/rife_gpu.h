#pragma once
// RIFE 4.15 lite flow+mask 推理（Intel GPU / NPU，OpenVINO 2026.5.1，C API，运行时动态加载）。
//
// 模型（两者同一份 ONNX reshape，静态 f32 输入）：
//   GPU 档 rife_gpu: weights\gpu\rife415_lite_flowonly_288x160.xml  [1,7,160,288]（H=160 W=288）
//   NPU 档 rife_npu: weights\gpu\rife415_lite_flowonly_128x256.xml  [1,7,128,256]（H=128 W=256）
//   out0 = flow [1,4,160,288] 低分辨率像素单位（flow0.xy = ch0..1，flow1.xy = ch2..3）
//   out1 = mask [1,1,160,288]（模型内已 sigmoid）
// 输入打包：[img0 RGB ×3 平面 | img1 RGB ×3 平面 | t 平面（全 0.5）] NCHW 行主序 f32 [0..1]。
//   img0/img1 = [3,H,W] f32 NCHW raw RGB（与 NPU 路径 npuin 写的布局完全一致）。
//   网络永远跑 t=0.5；t≠0.5 由 interp.frag 的 2t / 2(1-t) 流缩放 + A2 mask-odds 处理。
// 输出：out4 前 5 个平面 = flow0[2] | flow1[2] | mask[1]；5..8 平面不写（渲染器初始化时清零，
//   于是现有 npuout shader 读到的 res=0）。布局与 IfnetNpu 的 out4 前 5 平面相同。
//
// 与 IfnetNpu 相同的 InferBegin/InferEnd 异步接口 → 现有 NPU 异步流水线（depth 3 pending 对、
// 延迟 present）可以原样驱动。compile 用 INFERENCE_PRECISION_HINT=f16（OV 5.1 的 GPU f16 确定）。
// NPU 档（device="NPU"）另加 NPU_TURBO=YES + NPU_COMPILATION_MODE_PARAMS="optimization-level=2
// performance-hint-override=latency" → 本机 128×256 f16 3.43 ms / 30.23 dB（rife-exp 报告）。
#include <cstdint>

class RifeGpu {
 public:
  RifeGpu();
  ~RifeGpu();
  RifeGpu(const RifeGpu&) = delete;
  RifeGpu& operator=(const RifeGpu&) = delete;

  // model_xml: IR .xml；openvino_dir: 含 openvino_c.dll / GPU+NPU plugin 的目录。
  // width/height: 网络工作网格（rife_gpu: W=288 H=160；rife_npu: W=256 H=128）。
  // device: "GPU"（rife_gpu，默认）| "NPU"（rife_npu）。成功返回 true（含 read/compile/create/warmup）。
  bool Init(const wchar_t* model_xml, const wchar_t* openvino_dir, int width, int height,
            const char* device = "GPU");
  void Shutdown();

  // 同步推理（bench 用）：img0/img1 [3,H,W] f32，out4 为 8*H*W float（只写前 5 平面）。
  bool Infer(const float* img0, const float* img1, float* out4);
  // 异步：Begin = 输入 memcpy + start_async；End = wait + staging → out4（5 平面 memcpy）。
  bool InferBegin(const float* img0, const float* img1);
  bool InferEnd(float* out4);

  double last_infer_ms() const { return last_infer_ms_; }
  double last_total_ms() const { return last_total_ms_; }
  double last_copy_ms() const { return last_copy_ms_; }
  double last_wait_ms() const { return last_wait_ms_; }
  double last_outcopy_ms() const { return last_outcopy_ms_; }
  double compile_ms() const { return compile_ms_; }
  double warmup_ms() const { return warmup_ms_; }
  const char* last_error() const { return last_error_; }
  bool is_npu() const { return npu_; }
  int width() const { return w_; }
  int height() const { return h_; }
  int plane() const { return w_ * h_; }
  int in_floats() const { return 7 * plane(); }   // [img0 3 | img1 3 | t 1] 平面
  int out_floats() const { return 5 * plane(); }  // flow 4 | mask 1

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
  double compile_ms_ = 0.0;
  double warmup_ms_ = 0.0;
  char last_error_[256] = {};
  bool npu_ = false;
};
