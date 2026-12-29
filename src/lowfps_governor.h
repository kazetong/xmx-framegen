// lowfps_governor.h — 低帧节拍「防螺旋」策略（task-51 / lowfps-fix）
//
// 背景（LOWFPS_CADENCE.md / task-50 上线后事故，installed log 62328–62524，StellarBlade）：
//   旧 cadence 用「本对 dt」= 相邻渲染帧时间戳差（drain 跨度）做 Bresenham：
//     - GPU 被游戏占满 → 我们每对变慢 → WGC 池积压 → 有界 drain 丢掉中间帧 → 跨度 dt 变大
//     - dt 变大 → cadence 给更多帧（3→4→5→6）→ 一次 present 6 张（swapchain 8 张）
//       → present/acquire 阻塞 49→91→758→1516ms → 每对更慢 → 源读得更低 → 再 6x …
//   同时 wgc_capture 只对「保留帧」UpdateSourceTime → source_fps() 测的是消费速率/跨度，
//   不是真源到达率；掉队时读数同步变低，进一步骗 cadence 加帧。
//
// 本策略（全部纯逻辑，main.cpp 与 --lowfps-selftest / 重放共用）：
//   1) 有界：frames ≤ base_cap（默认 4；XMX_LOWFPS_CAP 可调 2..4；Renderer::kMaxPresentFrames=4）。
//   2) 真源：dt 由调用方传「真源到达间隔 EMA」（1000/source_arrival_fps），不再用 drain 跨度。
//   3) 按真源分档封顶（src gate）：≥30fps → base_cap；22–30 → 3；<22 → 2。
//   4) 低帧 guard（默认开，真源 EMA）：<12fps 持续 2s → 1x 直通；≥18fps 持续 2s → 恢复。
//   5) 压力退避（backoff，2.5s 迟滞）：
//        level 1 → frames=2（不再加帧）；
//        level 2 → 1x 直通（2x 仍掉队 → 直接 1x，不留在 40–60ms/对）。
//        触发：pair 级（只在本对 frames≥3 时）：presblk>40ms / pair wall>70ms / acquire>15ms；
//              窗口级（2s）：输出 fps < 0.75×期望 / pair 均间隔 > 1.5×真源间隔 /
//                            npuin+prevcopy+epoch > 14ms / presblk>22ms（严重）→ 升级；
//                            drain 丢帧率 >12%（≥4 帧）/ presblk>12 / pair 均 >1.25×T（轻）→ 退 level1。
//        恢复：level2 到期 → level1 探测 2.5s → 无压力才回正常 cadence（逐级）。
//   6) 60fps（真源 16.67ms，ratio=2.0）→ frames=2 逐项不变；pair 级触发要求 frames≥3 →
//      60fps（frames=2）不会被按对触发；窗口级只在掉队时触发（缓解日志噪声/误退）。
//
// env（main.cpp 解析）：
//   XMX_LOWFPS_AUTO=0     回旧 v9 公式；XMX_LOWFPS_CAP=2..4（默认 4）；
//   XMX_LOWFPS_SRC_GATE=0 关按真源分档；XMX_LOWFPS_BACKOFF=0 关压力退避；
//   XMX_FPS_GUARD=0/1（默认 1）；XMX_FPS_GUARD_FORCE=1/0（强制 1x/强制关）。
#pragma once

#include "lowfps_cadence.h"
#include <algorithm>
#include <cmath>
#include <cstdint>

// 压力退避原因（日志用）
enum LowfpsBackoffReason : int {
  kBoNone = 0,
  kBoPairPresblk = 1,   // 单对 presblk > 40ms
  kBoPairWall = 2,      // 单对 RenderPair 墙钟 > 70ms
  kBoPairAcq = 3,       // 单对 acquire > 15ms
  kBoWinOut = 4,        // 窗输出 fps < 0.75×期望
  kBoWinLag = 5,        // 窗 pair 均间隔 > 1.5×真源间隔（掉队）
  kBoWinSteps = 6,      // 窗 npuin+prevcopy+epoch > 14ms（GPU 步骤排队）
  kBoWinPresblk = 7,    // 窗 presblk > 22ms
  kBoWinDrop = 8,       // 窗 drain 丢帧率 > 12%（≥4 帧）
  kBoWinMild = 9,       // 窗轻级：presblk>12 或 pair 均 >1.25×T
};

inline const char* LowfpsBackoffReasonName(int r) {
  switch (r) {
    case kBoPairPresblk: return "pair presblk";
    case kBoPairWall: return "pair wall";
    case kBoPairAcq: return "pair acquire";
    case kBoWinOut: return "win out<期望";
    case kBoWinLag: return "win pair 掉队";
    case kBoWinSteps: return "win GPU 步骤慢";
    case kBoWinPresblk: return "win presblk";
    case kBoWinDrop: return "win drain drop";
    case kBoWinMild: return "win 轻压";
    default: return "-";
  }
}

// [startup-fast 2026-12-21] 窗口级「严重」原因（out 远不达标 / pair 掉队 / GPU 步骤慢 / presblk 高）。
//   startup-fast 只在严重窗触发 depth1→3 快路；轻级（drop / mild）不算。
inline bool LowfpsWindowReasonIsSevere(int r) {
  return r == kBoWinOut || r == kBoWinLag || r == kBoWinSteps || r == kBoWinPresblk;
}

struct LowfpsPolicyConfig {
  uint32_t base_cap = 4;         // cadence 硬上限（2..4）
  bool gate_by_source = true;    // 真源 EMA 分档封顶
  double gate_full_fps = 30.0;   // >= 此值 → base_cap
  double gate_mid_fps = 22.0;    // [mid, full) → 3；< mid → 2
  bool guard_enabled = true;
  bool guard_forced_on = false;
  bool guard_forced_off = false;
  double guard_lo = 12.0;
  double guard_hi = 18.0;
  double guard_hold_s = 2.0;
  bool backoff_enabled = true;
  double backoff_hold_s = 2.5;
  // [lowfps-fix] cadence 目标留 2% 余量：ratio_eff = T/D × 0.98 → 目标 ≈117.6fps 而不是 120.x
  //   （超 120 会把 FIFO 队列顶满 → present 阻塞）。60fps：1.96 → 走 <2.5 的固定 2x 分支。
  double cadence_headroom = 0.98;
  // [lowfps-fix] 分数节拍「滞回进入」：真源持续低才切 Bresenham 分数节拍（0.8s 迟滞）。
  //   [pace-smooth 2026-12-19] 门槛 46→59.5：48–59.5fps 也走分数节拍（2/3 交替填满 120Hz 显示槽），
  //   否则源 55fps 固定 2x → out 110 → 空槽/节奏不匀（用户反馈「偶尔一两帧卡手」）。
  //   退出 ≥ 60.0 持续 2s 才回固定整数倍（迟滞 0.5fps；60fps 区帧数在两条路径下都是 2）。
  //   frac_fixed2_min_fps 是 Step 内的「固定 2x 安全区」EMA 门（≥此值且 ratio≥1.97 → 固定 2x），
  //   默认 = frac_enter_fps；0 = 关闭近 2x 分数扩展（旧行为）。XMX_PACE_FRAC_MIN_FPS 可覆盖。
  bool frac_hysteresis = true;
  double frac_enter_fps = 59.5;
  double frac_enter_hold_s = 0.8;
  double frac_exit_fps = 60.0;
  double frac_exit_hold_s = 2.0;
  double frac_fixed2_min_fps = 59.5;
  // [flicker-fix 2026-12-21] ceil 模式的判据用 src EMA 的慢平滑（τ 秒；0=不滑 = 旧行为）。
  //   原因（live 00:49 实测）：源 EMA 每帧 EMA（0.8/0.2）在阈值附近抖动 → frac_exit 的 2s hold
  //   永远攒不满（src EMA 47→50.8→52.7 仍 frac_on=1，未退出分数节拍）。慢平滑后 2×slow 才稳。
  double frac_src_tau_s = 0.0;
  // pair 级（只在本对 frames>=3 时评估；60fps frames=2 永不触发）
  double bo_pair_presblk_ms = 40.0;
  double bo_pair_wall_ms = 70.0;
  double bo_pair_acq_ms = 15.0;
  // 窗口级（2s）
  //   [lowfps-fix] 0.75 → 0.55：out_short 只在「输出远不达标（≪目标）」时算严重（→1x）。
  //   p4 实测：level1(2x) 窗 out 85/120=0.71、pair 均 20.1ms（没掉队）却因 0.75 阈值被升到 1x，
  //   输出 56fps 反而更差。真正的 2x 掉队由 pair_lag/steps/presblk 抓（AUTO=0 段 out 0.18–0.42）。
  double bo_win_out_ratio = 0.55;   // out_fps < ratio × min(display, src×cap) → 严重
  double bo_win_pair_lag = 1.5;     // pair 均间隔 > lag × 真源间隔 → 严重（掉队）
  double bo_win_steps_ms = 14.0;    // npuin+prevcopy+epoch 窗均 > → 严重
  double bo_win_presblk_ms = 22.0;  // 窗均 presblk > → 严重
  double bo_win_drop_frac = 0.12;   // 丢帧率 > 且 ≥4 帧 → 轻
  double bo_win_mild_presblk = 12.0;
  double bo_win_mild_lag = 1.25;
  // [re9-degrade 2026-12-20] RE9 重载（GPU 饱和）：level2=1x 很便宜（源回 60fps），但 2.5s 后
  //   level2→level1 的 2x 探测立刻又掉队（CB1wait ~43ms → 20 对/s、out 43）。每次探测失败就把下一次
  //   level2(1x) 的保持时间翻倍（2.5→5→10→20s，封顶 backoff_hold_max_s），探针变稀；探测窗不再
  //   严重掉队（level1→0）则恢复基础值。默认开（仅 XMX_LOWFPS_BACKOFF=1 时生效）。
  //   env：XMX_LOWFPS_BACKOFF_ESCALATE=0 关；XMX_LOWFPS_BACKOFF_MAX_S=20 改封顶。
  bool backoff_escalate = true;
  double backoff_hold_max_s = 20.0;
  // [srcpause-fix 2026-12-20] 源暂停（菜单/加载等游戏不出新帧）≠ GPU 压力。
  //   pair wall 的绝大部分是 acquire 等图（acq > srcpause_acq_ms 且 ≥ srcpause_acq_frac×pair）
  //   → 视为源暂停：不触发/升级压力退避，反而清掉退避 streak（level/probe_fails/guard/frac/cadence），
  //   下一张源帧到来即回到正常 cadence。真低帧（42fps，acq 15–30ms，占比 <80%）不满足 → 老路径不变。
  //   env 在 main.cpp 解析：XMX_SRCPAUSE_RECOVER=0 关闭（A/B 旧行为）；XMX_SRCPAUSE_ACQ_MS=200；
  //   XMX_SRCPAUSE_ACQ_FRAC=0.8；XMX_SRCPAUSE_GAP_MS=150。
  bool srcpause_recover = true;
  double srcpause_acq_ms = 200.0;
  double srcpause_acq_frac = 0.8;
  // [srcpause-fix v2] live 实测（23:30:35）：开菜单那一下 = pair 725.1ms 但 acq 17.2ms（等图不主导），
  //   acq 规则接不住 → 仍然 level1→level2→hold 升级。所以「单对极端 stall」（pair > stall_ms=200ms）
  //   也算源暂停：清退避 streak + 宽限。真低帧（42fps）pair 40–60ms 永远达不到 200ms → 退避不变。
  double srcpause_stall_ms = 200.0;
};

// [flicker-fix 2026-12-21] XMX_LOWFPS_3X_CEIL（默认 90）：「2×源EMA 预测输出 < ceil 才用分数节拍(×3)；
//   ≥ ceil → 固定 2x（不高帧硬补 ×3）」。判据 = 2×src_EMA（预测输出），不是切换后的实际 out → 不因 out 抖动振荡。
//   例 ceil=90 → enter<45.0 fps / exit>=45.5 fps（+0.5fps 滞回，再叠 frac_enter_hold_s=0.8 / frac_exit_hold_s=2.0）。
//   ceil<=1 → 不生效（保留 frac_enter/exit 原值 = 旧行为）。
inline void LowfpsApply3xCeil(LowfpsPolicyConfig& cfg, double ceil_fps) {
  if (ceil_fps > 1.0) {
    const double mid = ceil_fps * 0.5;
    if (mid < cfg.frac_enter_fps) cfg.frac_enter_fps = mid;
    if (mid + 0.5 < cfg.frac_exit_fps) cfg.frac_exit_fps = mid + 0.5;
    cfg.frac_src_tau_s = 0.5;  // 判据用慢平滑 src EMA（τ=0.5s；用户要更快响应）
    cfg.frac_enter_hold_s = 0.5;  // 快响应 (原 0.8)
    cfg.frac_exit_hold_s = 1.0;   // 快响应 (原 2.0)
  }
}

// [flicker-fix 2026-12-21] present-stall watchdog 静默判定。
//   v11.9 live 根因（00:49/00:53）：高负载 depth1 → 1s 窗渲染 20fps<20 → soft reset 500ms → srcgap 300–440ms
//   → srcpause_recover(grace 6000ms) 每 4–5s 一次续期 → 窗级 ObserveWindow 永远被 grace 跳过 → 从没 level2
//   → 从没「depth 1→3 再试」（70s 卡在 render 20fps）。原来 watchdog 只看 stall_srcgap_until（2.5s），
//   2.5s 一过就再触发 → 自己暂停 → 又 srcgap → 死循环。现在 grace 内 watchdog 也静默（等宽限到期后
//   窗级 out<期望 正常触发 level2 → depth3）。
inline bool LowfpsStallWatchdogSuppressed(double now, double stall_srcgap_until,
                                          double srcpause_grace_until) {
  return now < stall_srcgap_until || now < srcpause_grace_until;
}

struct LowfpsWindow {
  uint32_t pairs = 0;        // 本窗渲染对数
  uint32_t frames = 0;       // 本窗输出帧数
  uint32_t dropped = 0;      // 本窗 drain 丢帧数
  double win_sec = 0.0;      // 本窗时长（s）
  double src_fps = 0.0;      // 真源到达 EMA（fps）
  double display_hz = 120.0;
  double presblk_ms = 0.0;   // 窗均 present 阻塞（[perf] presblk）
  double steps_ms = 0.0;     // 窗均 npuin + prevcopy + epoch
  double out_fps = 0.0;      // 实际输出 fps（Σframes / win_sec）
};

struct LowfpsDecision {
  uint32_t frames = 2;
  bool drive = false;       // true = 走 cadence t 路径（t_i=i*D/dt 或封顶 i/n）
  bool guard_on = false;
  bool backoff = false;
  int backoff_level = 0;    // 0/1/2
  uint32_t cap = 4;         // 本对生效的 cap（guard/backoff 时 1/2）
  bool capped = false;      // cadence 被 cap 截顶（t 用 i/n 均分）
};

class LowfpsGovernor {
 public:
  LowfpsPolicyConfig cfg;
  LowfpsCadence cad;

  // ---- 状态（main 只读；日志/统计用）----
  bool guard_on = false;
  int backoff_level = 0;        // 0=正常, 1=frames=2, 2=1x 直通
  int backoff_reason = 0;
  uint32_t backoff_count = 0;   // 累计进入退避次数（level0→1 或 1→2）
  double backoff_until = 0.0;
  bool guard_just_on = false, guard_just_off = false;
  bool backoff_just_on = false, backoff_just_off = false;
  double guard_below_since = 0.0, guard_above_since = 0.0;
  bool frac_on = false;  // 分数节拍模式（Bresenham）；false=固定整数倍（60fps→2 等）
  double frac_low_since = 0.0, frac_high_since = 0.0;
  double frac_src_slow = 0.0, frac_src_slow_t = 0.0;  // ceil 判据用的 src EMA 慢平滑（τ=cfg.frac_src_tau_s）
  int backoff_probe_fails = 0;   // 连续「level2→level1 2x 探测窗又严重掉队」次数（指数保持用）
  bool backoff_probe = false;    // 当前 level1 是否为 level2 到期后的 2x 探测
  uint32_t srcpause_count = 0;   // [srcpause-fix] 累计「源暂停」恢复次数

  void Reset() {
    cad.Reset();
    guard_on = false;
    backoff_level = 0;
    backoff_reason = 0;
    backoff_until = 0.0;
    guard_below_since = guard_above_since = 0.0;
    guard_just_on = guard_just_off = false;
    backoff_just_on = backoff_just_off = false;
    backoff_probe_fails = 0;
    backoff_probe = false;
    frac_on = false;
    frac_low_since = frac_high_since = 0.0;
    frac_src_slow = 0.0;
    frac_src_slow_t = 0.0;
  }

  // [re9-degrade] present-stall 软复位专用：清 cadence/guard/frac 等瞬态，但**保留 GPU 饱和退避**。
  //   背景：v11.1 live 里长 1x 保持后第一次 2x 探测的 NPU 推理要 ~500ms（idle 后首推冷启动，
  //   CB1wait 正常 0.2–12ms）→ present-stall 软复位 → 原 Reset() 把 streak 清零 → 永远 2.5s 起步。
  //   · 软复位时若是 level2(1x)：保留 level2 与剩余 backoff_until（场景仍 GPU-bound）。
  //   · 若是 level1 的 2x 探测（backoff_probe）：把这次软复位记作一次探测失败 → probe_fails++、
  //     level2、按指数升级 hold（2.5→5→10→20s 封顶）→ 不再回到 2.5s 起步。
  //   · 其它情况走普通 Reset。返回 true 表示复位后仍处于 backoff。
  bool ResetSoftKeepBackoff(double now) {
    const bool was_l2 = backoff_level == 2;
    const bool was_probe = backoff_probe;
    const int fails = backoff_probe_fails;
    const int reason = backoff_reason;
    const uint32_t cnt = backoff_count;
    const double until = backoff_until;
    Reset();
    if (was_l2) {
      backoff_level = 2;
      backoff_reason = reason;
      backoff_count = cnt;
      backoff_probe_fails = fails;
      backoff_until = std::max(until, now + 1.0);
      backoff_probe = false;
      return true;
    }
    if (was_probe) {
      backoff_probe_fails = fails + 1;  // fails was saved before Reset()
      const int sh = std::min(backoff_probe_fails, 4);
      const double hold =
          std::min(cfg.backoff_hold_max_s, cfg.backoff_hold_s * double(1 << sh));
      backoff_level = 2;
      backoff_reason = reason ? reason : kBoWinOut;
      backoff_count = cnt + 1;
      backoff_until = now + hold;
      backoff_probe = false;
      return true;
    }
    return false;
  }

  // [srcpause-fix 2026-12-20] 源暂停判定（RE9 菜单事故 log 200125：pair 407.9ms / acq 400.7ms /
  //   presblk 0.0）。pair wall 几乎全是「等图」(acquire) → 不是在等 GPU 干活，不是 GPU 压力。
  //   阈值：acq > srcpause_acq_ms（默认 200ms）**且** acq ≥ srcpause_acq_frac（默认 0.8）× pair wall。
  //   真低帧（源 ~42fps，acq 15–30ms，pair 40–60ms → 占比 ≤50%）永不满足 → 退避路径保持原样。
  bool IsSourcePausePair(double pair_ms, double acq_ms) const {
    if (!cfg.srcpause_recover) return false;
    if (acq_ms <= cfg.srcpause_acq_ms) return false;
    return acq_ms >= cfg.srcpause_acq_frac * pair_ms;
  }

  // [srcpause-fix v2] 单对极端 stall（菜单刚打开那一下：pair 725ms，acq 17.2ms）也算暂停。
  bool IsSourceStallPair(double pair_ms) const {
    if (!cfg.srcpause_recover) return false;
    return pair_ms > cfg.srcpause_stall_ms;
  }

  // [srcpause-fix] [srcgap] 大空档是否为「离群暂停」：> max(min_gap_ms, 4×稳态源间隔 EMA)。
  //   稳态 4fps（EMA 250ms）的每帧 250ms 空档 → 250 < 1000 → 不算暂停（guard 低帧保护仍照旧）；
  //   52fps（EMA 19ms）菜单停 275ms → 275 > 150 → 算暂停。
  bool IsSourceGapPause(double gap_ms, double steady_src_ms,
                        double min_gap_ms = 150.0) const {
    if (!cfg.srcpause_recover) return false;
    return gap_ms > std::max(min_gap_ms, 4.0 * steady_src_ms);
  }

  // [srcpause-fix] 源暂停恢复：与失焦暂停后 restart 等价 —— 清 backoff_level / probe_fails /
  //   guard / frac / cadence（Reset()），backoff_count 累计保留、另计 srcpause_count。
  //   main 在调用后再清窗口/EMA/history（focus_reset_runtime），并在下一张源帧到来后正常起步。
  void NoteSourcePause(double /*now*/) {
    if (!cfg.srcpause_recover) return;
    ++srcpause_count;
    Reset();
  }

  // pair 级入口：本对是源暂停 → NoteSourcePause 并返回 true（main 记 [srcpause]，跳过 ObservePair /
  //   短探测失败判定）；返回 false 时调用方继续原有退避判定。XMX_SRCPAUSE_RECOVER=0 时恒 false
  //   → 完全回到旧行为（菜单 pair 仍按 pair wall 触发 level1）。
  bool ObserveSourcePause(double now, double pair_ms, double acq_ms) {
    if (!IsSourcePausePair(pair_ms, acq_ms) && !IsSourceStallPair(pair_ms)) return false;
    NoteSourcePause(now);
    return true;
  }

  // [re9-degrade v11.3] 原生直通（level2）到期 → 开始一次「短探测」：level2 → level1(2x)，
  //   上限 backoff_hold_s(2.5s)。配合 main 的「单对 pair_wall>阈值 立即 ProbeFailNow」用：
  //   探测通常只持续 1 对（~几十 ms），不再整窗 2s 掉到 40fps。
  void BeginProbe(double now) {
    if (backoff_level != 2) return;
    backoff_level = 1;
    backoff_probe = true;
    backoff_until = now + cfg.backoff_hold_s;
    cad.Reset();
  }

  // [re9-degrade v11.3] 短探测一对就失败 → 直接回 level2，按 probe_fails 指数升级 hold
  //   （2.5→5→10→20s 封顶），不等 2s 窗判定。返回 true 表示确实从探测转回了 level2。
  bool ProbeFailNow(double now) {
    if (backoff_level != 1 || !backoff_probe) return false;
    backoff_probe_fails = std::min(backoff_probe_fails + 1, 8);
    const int sh = std::min(backoff_probe_fails, 4);
    const double hold = std::min(cfg.backoff_hold_max_s, cfg.backoff_hold_s * double(1 << sh));
    backoff_level = 2;
    backoff_reason = kBoWinLag;
    ++backoff_count;
    backoff_until = now + hold;
    backoff_probe = false;
    cad.Reset();
    return true;
  }

  // 分数节拍滞回（见 cfg.frac_* 注释）
  void UpdateFracMode(double now, double src_fps) {
    if (!cfg.frac_hysteresis) {
      frac_on = true;
      return;
    }
    if (!frac_on) {
      if (src_fps > 1.0 && src_fps < cfg.frac_enter_fps) {
        if (frac_low_since <= 0.0) frac_low_since = now;
        if (now - frac_low_since >= cfg.frac_enter_hold_s) frac_on = true;
      } else {
        frac_low_since = 0.0;
      }
    } else if (src_fps >= cfg.frac_exit_fps) {
      if (frac_high_since <= 0.0) frac_high_since = now;
      if (now - frac_high_since >= cfg.frac_exit_hold_s) frac_on = false;
    } else {
      frac_high_since = 0.0;
    }
  }

  // 真源 EMA → cap 分档（≥30 → base_cap；22–30 → 3；<22 → 2）
  uint32_t CapForSource(double src_fps) const {
    uint32_t cap = std::max<uint32_t>(cfg.base_cap, 2u);
    if (cfg.gate_by_source && src_fps > 0.0) {
      if (src_fps < cfg.gate_mid_fps) cap = std::min<uint32_t>(cap, 2u);
      else if (src_fps < cfg.gate_full_fps) cap = std::min<uint32_t>(cap, 3u);
    }
    return cap;
  }

  // guard 状态机（每对调用一次；两种模式共用；真源 EMA）
  void UpdateGuard(double now, double src_fps) {
    const bool prev = guard_on;
    guard_just_on = guard_just_off = false;
    if (cfg.guard_forced_on) {
      guard_on = true;
    } else if (!cfg.guard_enabled || cfg.guard_forced_off) {
      guard_on = false;
      guard_below_since = guard_above_since = 0.0;
    } else if (src_fps > 1.0) {
      if (!guard_on) {
        if (src_fps < cfg.guard_lo) {
          if (guard_below_since <= 0.0) guard_below_since = now;
          if (now - guard_below_since >= cfg.guard_hold_s) {
            guard_on = true;
            guard_below_since = guard_above_since = 0.0;
            backoff_level = 0;
            backoff_until = 0.0;
            cad.Reset();
          }
        } else {
          guard_below_since = 0.0;
        }
      } else if (src_fps >= cfg.guard_hi) {
        if (guard_above_since <= 0.0) guard_above_since = now;
        if (now - guard_above_since >= cfg.guard_hold_s) {
          guard_on = false;
          guard_below_since = guard_above_since = 0.0;
          cad.Reset();
        }
      } else {
        guard_above_since = 0.0;
      }
    }
    if (!prev && guard_on) guard_just_on = true;
    if (prev && !guard_on) guard_just_off = true;
  }

  // cadence 决策（guard 已由 UpdateGuard 更新）。now = 秒。
  LowfpsDecision Decide(double now, double dt_true_ms, double src_fps, double disp_ms) {
    LowfpsDecision d;
    // 退避到期：level2 → level1（探测 2x）；level1 → 0（回 cadence）
    if (backoff_level > 0 && now >= backoff_until) {
      if (backoff_level == 2) {
        backoff_level = 1;
        backoff_until = now + cfg.backoff_hold_s;
        backoff_probe = true;
      } else {
        backoff_level = 0;
        backoff_until = 0.0;
        backoff_probe = false;
        backoff_probe_fails = 0;  // 探测窗安然度过 → 下次从基础保持时间重新开始
        backoff_just_off = true;
      }
    }
    d.guard_on = guard_on;
    d.backoff_level = backoff_level;
    if (guard_on || backoff_level == 2) {
      cad.Reset();
      d.frames = 1;
      d.drive = false;
      d.backoff = backoff_level == 2;
      d.cap = 1;
      return d;
    }
    if (backoff_level == 1) {
      cad.Reset();
      d.frames = 2;
      d.drive = false;
      d.backoff = true;
      d.cap = 2;
      return d;
    }
    const uint32_t cap = CapForSource(src_fps);
    if (cfg.frac_src_tau_s > 0.0 && src_fps > 1.0) {
      if (frac_src_slow <= 0.0) {
        frac_src_slow = src_fps;
        frac_src_slow_t = now;
      } else {
        const double dts = std::clamp(now - frac_src_slow_t, 0.0, 0.25);
        const double a = 1.0 - std::exp(-dts / cfg.frac_src_tau_s);
        frac_src_slow += a * (src_fps - frac_src_slow);
        frac_src_slow_t = now;
      }
    }
    UpdateFracMode(now, (cfg.frac_src_tau_s > 0.0 && frac_src_slow > 1.0) ? frac_src_slow : src_fps);
    uint32_t n;
    if (frac_on) {
      // 真源持续低：Bresenham 分数节拍（2/3、3/4、4…）填满显示槽（留 2% 余量）。
      // [pace-smooth] 传 src_fps：源 EMA 仍 ≥ 59.5 且 ratio≥1.97 → Step 内固定 2x 安全区
      //   （60fps 不退化）；源 EMA 低 → 48–59.5fps 也走 Bresenham（2/3 交替，out→117.6）。
      n = cad.Step(dt_true_ms * cfg.cadence_headroom, disp_ms, cap, src_fps,
                   cfg.frac_fixed2_min_fps);
    } else {
      // 固定整数倍（近 2x 区 / 抖动期）：n = clamp(floor(T/D), 2, cap) —— 不超 120、不加帧；
      //   高刷新源（ratio<2）仍走旧四舍五入（可 1x）。用整数 dt 喂 Step 保持 capped/t 语义一致。
      const double ratio = (dt_true_ms > 0.0 ? dt_true_ms : (1000.0 / std::max(src_fps, 1.0))) / disp_ms;
      int raw_tgt;
      if (ratio < 2.0) {
        raw_tgt = static_cast<int>(std::lround(ratio));
        if (raw_tgt < 1) raw_tgt = 1;
      } else {
        raw_tgt = static_cast<int>(std::floor(ratio + 1e-9));
      }
      int tgt = raw_tgt;
      if (tgt > static_cast<int>(cap)) tgt = static_cast<int>(cap);
      if (tgt < 1) tgt = 1;
      n = cad.Step(double(tgt) * disp_ms, disp_ms, cap);
      if (raw_tgt > static_cast<int>(cap)) cad.last_capped = true;  // 被 cap 截顶 → t 用 i/n 均分
    }
    d.frames = n;
    d.drive = true;
    d.cap = cap;
    d.capped = cad.last_capped;
    return d;
  }

  // pair 级压力（RenderPair 之后；只在 frames_used>=3 时评估；返回原因 0=无触发）
  int ObservePair(double now, uint32_t frames_used, double pair_ms, double presblk_ms,
                  double acq_ms) {
    if (!cfg.backoff_enabled || guard_on) return 0;
    if (frames_used < 3) return 0;  // 60fps(2)/退避(2/1) 不按对触发，避免误退
    int why = 0;
    if (presblk_ms > cfg.bo_pair_presblk_ms) why = kBoPairPresblk;
    else if (pair_ms > cfg.bo_pair_wall_ms) why = kBoPairWall;
    else if (acq_ms > cfg.bo_pair_acq_ms) why = kBoPairAcq;
    if (!why) return 0;
    // pair 级 → 先退 level1（frames=2）；若已在 level1 只续期（frames=2 时不会再按对触发）
    EnterBackoff(now, why, /*to_level=*/1);
    return why;
  }

  // 窗口级压力（2s 一次；返回原因 0=无触发）。这里升级逻辑：
  //   level0 + (严重|轻) → level1；level1 + 严重 → level2(1x)；否则只续期。
  int ObserveWindow(double now, const LowfpsWindow& w) {
    if (!cfg.backoff_enabled || guard_on) return 0;
    if (w.pairs == 0 || w.win_sec <= 0.0) return 0;
    const double src_fps = w.src_fps > 1.0 ? w.src_fps : 0.0;
    const double T = src_fps > 0.0 ? 1000.0 / src_fps : 0.0;
    const double avg_pair = w.win_sec * 1000.0 / double(w.pairs);
    const uint32_t cap_now =
        backoff_level == 2 ? 1u : (backoff_level == 1 ? 2u : CapForSource(src_fps));
    // [re9-degrade] 期望输出按「本窗实际平均 frames」封顶：否则 1x 保持到期、level1 2x 探测刚跑
    //   了 2 对的边界窗（pairs=111, frames=113 → out≈55，但 level1 的 cap=2 → 期望 120）会被
    //   误判 out_short → 记一次「探测失败」→ 又进 20s 保持，永远测不到真正的 2x 探测窗。
    //   封顶后：只跑 1x 的边界窗 expected≈src → 不触发；整窗 2x 仍掉队（avg≈2、out 43）才触发。
    const double avg_frames_win = w.pairs > 0 ? double(w.frames) / double(w.pairs) : 0.0;
    const double eff_cap = avg_frames_win > 1.0 ? std::min(double(cap_now), avg_frames_win) : 1.0;
    const double expected_out =
        (w.display_hz > 1.0 && src_fps > 0.0)
            ? std::min(w.display_hz, src_fps * eff_cap)
            : 0.0;
    // [re9-degrade] 只有「本窗大多真的在跑 2x+ cadence（avg frames >1.5）」才用窗口级判据。
    //   1x 保持到期后的第一个边界窗往往只赶上了 1 对 2x（实测 pairs=105, frames=106 → 1×104 2×1），
    //   那一对的 epoch=46.7ms 被当成整窗 steps → 误判「探测失败」，立即又锁 20s 保持，永远测不到
    //   真正的 2x 探测窗。没有跑满的插帧窗就不下结论，让 level1(2x) 再跑一个完整窗。
    const bool cadence_win = avg_frames_win > 1.5;
    const bool out_short =
        cadence_win && expected_out > 1.0 && w.out_fps > 0.0 &&
        w.out_fps < cfg.bo_win_out_ratio * expected_out;
    const bool pair_lag = cadence_win && T > 1.0 && avg_pair > cfg.bo_win_pair_lag * T;
    const bool steps_hi = cadence_win && w.steps_ms > cfg.bo_win_steps_ms;
    const bool presblk_hi = cadence_win && w.presblk_ms > cfg.bo_win_presblk_ms;
    const bool severe = out_short || pair_lag || steps_hi || presblk_hi;
    const double seen = double(w.pairs) + double(w.dropped);
    const double drop_frac = seen > 0.0 ? double(w.dropped) / seen : 0.0;
    const bool drop_hi = w.dropped >= 4 && drop_frac > cfg.bo_win_drop_frac;
    const bool mild = cadence_win &&
                      (drop_hi || w.presblk_ms > cfg.bo_win_mild_presblk ||
                       (T > 1.0 && avg_pair > cfg.bo_win_mild_lag * T));
    int why = 0;
    if (out_short) why = kBoWinOut;
    else if (pair_lag) why = kBoWinLag;
    else if (steps_hi) why = kBoWinSteps;
    else if (presblk_hi) why = kBoWinPresblk;
    else if (mild) why = drop_hi ? kBoWinDrop : kBoWinMild;
    // [re9-degrade] level1 的 2x 探测窗若正好跨在 1x→2x 切换上（avg frames<1.5）不能判「探测成功」：
    //   给探测续 2.5s，保证下一个完整 2x 窗被评估。否则 level1 到期→level0（fails 清零）→
    //   下一整窗 cadence 又崩 → 又从 2.5s 起步，指数退避全部作废（15:58 实测：1×54 2×21
    //   avg1.28 未触发 → 退避=0 → 下一窗 2×38+3×2 → 保持 2.5s 探测失败 0）。
    if (!why && !cadence_win && backoff_level == 1 && backoff_probe) {
      backoff_until = std::max(backoff_until, now + cfg.backoff_hold_s);
    }
    if (!why) return 0;
    // [re9-degrade v11.5] 探测窗里的「轻级」不算失败：depth3 时 drain drop ~14% 是流水线多持有
    //   WGC 帧的正常代价、pair acquire 等待也是 depth3 的代价（main 切 depth3 时已把这俩阈值放宽）。
    //   只有 severe（out 远不达标 / pair 掉队 / GPU 步骤慢）才判探测失败；否则探测到期 → level0。
    if (!severe && backoff_level == 1 && backoff_probe) return 0;
    // 窗口级：严重（输出远不达标 / 2x 也掉队 / GPU 步骤慢 / presblk 高）→ 直接 level2（1x 直通）；
    //         轻级（drain 丢帧率 / presblk 12–22 / pair 均 >1.25×T）→ level1（frames=2）。
    // level1 期间再遇严重 → 升 level2（2x 仍 40–60ms/对 → 及时 1x）。
    if (severe) {
      if (backoff_level < 2) {
        double hold = cfg.backoff_hold_s;
        if (backoff_level == 0) {
          backoff_probe_fails = 0;  // 正常 cadence 下第一次严重掉队 → 基础 1x 保持
        } else if (backoff_probe && cfg.backoff_escalate) {
          ++backoff_probe_fails;    // 2x 探测失败 → 1x 保持 ×2（封顶）
          const int sh = std::min(backoff_probe_fails, 4);
          hold = std::min(cfg.backoff_hold_max_s, cfg.backoff_hold_s * double(1 << sh));
        }
        backoff_level = 2;
        ++backoff_count;
        backoff_reason = why;
        backoff_just_on = backoff_just_on || (backoff_count == 1);
        backoff_until = now + hold;
        backoff_probe = false;
      } else {
        backoff_until = std::max(backoff_until, now + cfg.backoff_hold_s);
      }
    } else {
      // 轻级：level0→level1(frames=2)；level1 续期。
      // level2(1x) 时**不**因轻级续期 —— 1x 下 out≈源率，drain 丢帧 10–20% 是正常（我们只显示 1 帧/源帧），
      // 若按轻级续期会永远锁死在 1x（p4 实测：1x 窗 drop 17/102 → 一直 level2）。
      if (backoff_level == 0) EnterBackoff(now, why, /*to_level=*/1);
      else if (backoff_level == 1) backoff_until = std::max(backoff_until, now + cfg.backoff_hold_s);
    }
    return why;
  }

  // 供 main 日志：当前退避剩余秒数
  double BackoffLeft(double now) const {
    return backoff_level > 0 ? std::max(0.0, backoff_until - now) : 0.0;
  }

 private:
  void EnterBackoff(double now, int why, int to_level) {
    if (backoff_level < to_level) {
      backoff_level = to_level;
      ++backoff_count;
      backoff_reason = why;
      backoff_until = now + cfg.backoff_hold_s;
      backoff_just_on = true;
      backoff_probe = false;
    } else {
      backoff_until = std::max(backoff_until, now + cfg.backoff_hold_s);
    }
  }
};
