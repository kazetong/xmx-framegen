// lowfps_cadence.h — 低帧自适应分数节拍（task-50 / lowfps-cadence）
//
// 问题：源帧低于显示刷新率的一半时（如 120Hz 下 25fps），旧逻辑把每对固定成 2x/4x
//       （round(120/src) 再 clamp 1..4）→ 输出 <120fps；每源帧只填 2~4 个 vsync，
//       剩下的显示槽空掉 → 节奏「诡异」+ 偶尔掉输出帧。60fps 时 2x=120 正好满。
//
// 办法（Bresenham 分数累计器）：按「本对实际源间隔 dt」与显示间隔 D=1000/display_hz：
//     acc += dt / D;  n = floor(acc);  acc -= n;   n = clamp(n, 2, kMaxPresentFrames)
//   平均 n = dt/D → 输出 ≈ display_hz（120fps）。
//     60fps → 2（与旧行为逐项相同）
//     50fps → 2/3 交替（平均 2.4）
//     45fps → 2/3；40fps → 3；30fps → 4；25fps → 4/5（平均 4.8）；20fps → 6
//     15–19fps → 封顶 6（18fps→108fps、15fps→90fps；kMaxPresentFrames=6，swapchain 8 张
//     图下 acquire 8/8 会死锁——见 vk_renderer.h 注释）
//   高刷新源（dt/D < 1.5，即源 > ~80fps）仍用旧四舍五入规则（可 1x 直通，不硬补成 2x）。
//   丢帧/跨度大（本对 dt=33ms 而非 16.7ms）→ 自动多补（n=4）把空掉的显示槽填上。
//
// [pace-smooth 2026-12-19] 48–60fps 也纳入分数节拍（目标 120Hz）：
//   旧 task-51 为防「60fps 边缘 Bresenham 偶发 3 帧 → 输出 122>120 → FIFO 阻塞/退避」，
//   把 ratio<2.5（>~48fps）全固定成四舍五入 2x。副作用：源 55fps → out 110（屏 120）→
//   每对占不满显示槽 → 空槽/节奏不匀（用户反馈「偶尔一两帧卡手」）。
//   现在：ratio∈[1.97,2.5) 且「源 EMA ≥ fixed2_min_fps (默认 59.5)」→ 仍固定 2x（60fps 安全区，
//   逐项不变）；源 EMA < 59.5 的 48–59.5fps → 走 Bresenham 2/3 交替（带 0.98 headroom，目标 117.6）。
//   注意 60fps + headroom 的 ratio=1.96 < 1.97 → 仍走旧四舍五入 → 2 帧，不会退化。
//   ratio<1.97（高刷源 >~61fps，1x 直通等）与 ratio≥2.5 的旧路径不变。
//   src_ema_fps 默认 1e9 = 「源高置信 60 区」→ 保持旧行为（直接调用 Step 的 selftest 逐项不变；
//   governor 会传真实源 EMA）。
//
// t 序列对齐显示槽：t_i = i * D / dt（i=1..n-1），真实帧 t=1。
//   （Renderer::RecordPresentCommands 的 t = t_base + (i+1)*t_step；低帧自适应路径
//     main 设 t_base=0 且 set_timing(dt, D) → t_step = D/dt。若被 max_frames 截顶
//     （dt/D > n，如 15fps→6），则 t_step = 1/n → t_i = i/n 均分整个源间隔，避免
//     最后一步从 i*D/dt 猛跳到 1。）
//
// 这个头是纯逻辑（不依赖 Windows/Vulkan），main.cpp 与 --cadence-selftest 共用，
// 也便于离线数值验证。env XMX_LOWFPS_AUTO=0 → main 完全走旧逻辑（不调用本类）。
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

struct LowfpsCadence {
  static constexpr uint32_t kMinFrames = 2;  // 低帧段最少 2x（60fps→2 与旧行为一致）
  static constexpr double kFixed2MinRatio = 1.97;  // 固定 2x 安全区下界（60fps×0.98=1.96 不在内）
  static constexpr double kFixed2MinEmaFps = 59.5; // 固定 2x 安全区的源 EMA 门（默认）
  double acc = 0.0;                          // Bresenham 余数，始终 [0,1)
  uint32_t last_frames = 0;                  // 上一次 Step 的 n（clamp 后）
  uint32_t last_raw_frames = 0;              // 上一次 floor(acc)（clamp 前；日志/验证用）
  double last_dt_ms = 0.0;                   // 上一次 Step 的 dt
  double last_ratio = 0.0;                   // 上一次 dt/D
  bool last_hi_fps = false;                  // 上一次走了高刷新源旧规则
  bool last_capped = false;                  // 上一次被 max_frames 截顶（源 < 15fps）

  void Reset() {
    acc = 0.0;
    last_frames = 0;
    last_raw_frames = 0;
    last_dt_ms = 0.0;
    last_ratio = 0.0;
    last_hi_fps = false;
    last_capped = false;
  }

  // dt_ms: 本对实际源间隔（WGC SystemRelativeTime 差；无效时用源间隔 EMA 兜底）
  // D_ms:  显示间隔 = 1000 / display_hz
  // src_ema_fps: 「真源到达率」EMA（fps）。< fixed2_min_fps 时 48–59.5fps 走 Bresenham；
  //   ≥ 该值且 ratio≥1.97 → 固定 2x 安全区。默认 1e9 = 旧行为（不做 48–60 分数扩展）。
  // fixed2_min_fps: 固定 2x 安全区的源 EMA 门（0 = 关闭该门 → 近 2x 区一律固定，旧行为）。
  // 返回：本对要呈现的帧数 n（n-1 张合成 + 1 张真实帧）。
  uint32_t Step(double dt_ms, double D_ms, uint32_t max_frames,
                double src_ema_fps = 1.0e9,
                double fixed2_min_fps = kFixed2MinEmaFps) {
    last_dt_ms = dt_ms;
    if (!(dt_ms > 0.0) || !(D_ms > 0.0) || max_frames < kMinFrames) {
      last_frames = kMinFrames;
      last_raw_frames = kMinFrames;
      last_ratio = 0.0;
      last_hi_fps = false;
      last_capped = false;
      return last_frames;
    }
    const double ratio = dt_ms / D_ms;
    last_ratio = ratio;
    last_capped = false;
    // [pace-smooth] 近 2x 区只在「源 EMA ≥ 门」时固定 2x；源 EMA 低（48–59.5fps）→ 落到 Bresenham。
    const bool fixed2_zone =
        ratio >= kFixed2MinRatio && ratio < 2.5 && src_ema_fps >= fixed2_min_fps;
    if (ratio < kFixed2MinRatio || fixed2_zone) {
      // [lowfps-fix / task-51] 固定四舍五入路径。task-51 当年把整段 ratio<2.5（>~48fps）都放
      //   这里，为避免 59–60fps 边缘 Bresenham 偶发 3 帧（3 帧/对 @60fps → 输出 122fps > 120Hz
      //   → FIFO 阻塞 → 压力退避）。[pace-smooth] 现在只有两条还在走它：
      //   * ratio < 1.97：高刷源（>~61fps，含 >80fps 的 1x 直通旧规则）——未改；
      //   * ratio∈[1.97,2.5) 且源 EMA ≥ fixed2_min_fps(59.5)：60fps 安全区（60fps×0.98=1.96 还
      //     在区外，会落到下面的 Bresenham；但 1.96<2 → raw=1 → clamp 2 → 仍恒 2，逐项不变）。
      //   48–59.5fps（源 EMA 低）不再固定 2x，而是落到下面 Bresenham 2/3 交替填满显示槽。
      last_hi_fps = true;
      uint32_t n = static_cast<uint32_t>(std::floor(ratio + 0.5));
      const uint32_t lim = std::max(1u, std::min(max_frames, 4u));
      last_capped = n > lim;
      n = std::clamp(n, 1u, lim);
      last_raw_frames = n;
      last_frames = n;
      acc = 0.0;
      return n;
    }
    last_hi_fps = false;
    double a = acc + ratio;
    // 1e-9：抵消 0.2+4.8=4.999999999999999 这类浮点边界（25fps 第 5 对 → 5 而不是 4）。
    // 比值只是「略小于整数」（时间戳量化，如 33.3333ms/8.3333ms=3.999996）时余数会自动补回。
    uint32_t raw = static_cast<uint32_t>(std::floor(a + 1e-9));
    last_raw_frames = raw;
    uint32_t n = std::clamp(raw, kMinFrames, max_frames);
    last_capped = raw > max_frames;
    // 只有被 clamp 时（raw<2 或 raw>max）余数才会越界；bound 到 [0,1) 防漂移。
    a -= static_cast<double>(n);
    acc = std::clamp(a, 0.0, 0.999999);
    last_frames = n;
    return n;
  }
};

// 低帧自适应路径的 t 序列（对齐显示槽）：t_i = i * D / dt，i=1..n-1；真实帧 t=1。
// 与 Renderer::RecordPresentCommands 完全同式（t_base + float(i+1)*t_step，
// t_base=0、t_step=D/dt）——用同样的 float 运算，离线/自测可逐位对照。
inline float LowfpsTStep(float dt_ms, float D_ms) {
  return (dt_ms > 1.0f && D_ms > 0.1f) ? (D_ms / dt_ms) : 1.0f;
}
inline float LowfpsTAt(uint32_t i, float dt_ms, float D_ms, float t_base = 0.0f) {
  return std::clamp(t_base + static_cast<float>(i) * LowfpsTStep(dt_ms, D_ms), 0.05f, 0.95f);
}

// [pacing2x] 2x 节拍器的等待 / 下一次 due 决策（纯逻辑；Renderer::Pace2xBeforePresent 与
//   --cadence-selftest 共用）。gap_ms = src_interval_ms / count（2x：pair 周期的一半）。
//   now / due 为秒；due<=0 视为未初始化（=now）。
//   now < due → wait_ms>0（等到 due）；now >= due → wait=0 且 late_ms>0（迟到不补 burst）。
//   下一次 due 一律以「本次实际开始时刻 + gap」重算（不是旧 due + gap）→ 迟到不会连发。
struct Pace2xStep {
  double wait_ms = 0.0;
  double late_ms = 0.0;
};
inline Pace2xStep Pace2xDecide(double now, double due, double gap_ms) {
  Pace2xStep s{};
  if (!(gap_ms > 0.0)) return s;
  if (due <= 0.0) due = now;
  if (now < due) s.wait_ms = (due - now) * 1000.0;
  else s.late_ms = (now - due) * 1000.0;
  return s;
}
inline double Pace2xNextDue(double actual_start, double gap_ms) {
  return actual_start + gap_ms * 0.001;
}
