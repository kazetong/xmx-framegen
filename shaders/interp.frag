#version 460
// 合成：用「当前帧 -> 上一帧」的光流，把两帧按其时间位置混合。
//   t = 1.0  -> 直接输出当前帧（真实帧，不经过光流）
//   t = 0.5  -> 输出正中间的合成帧
//
// 三条针对游戏画面的保护：
//   1) 静止区域直接透传当前帧（HUD/文字/UI 不会被混合，避免发虚）
//   2) 大位移时把权重压向当前帧（快速运动下中间帧本就不可信，宁可少插不糊）
//   3) 前后向一致性加权（遮挡/新露出区域更信当前帧）
//
// [XMX_MEANCAND] Frayxel 均值候选回退（pad==2，默认开）：
//   小位移（两向流都 <0.5px）但两帧确有差异的 A3 早退像素，原先直接输出 cur（t=1 那一帧），
//   在 t=.5 等于把中间帧偷换成后帧；改为输出同位置时间均值候选 (1-t)*prev(p)+t*cur(p)
//   （t=.5 即 (A+B)/2）。diff<=0.003 的真静止像素仍透传 cur（避免 TAA 抖动/发虚）。
//
// 采样优化：
//   静止像素早退（HUD 屏占比常 > 50%，省 3 次采样）；
//   uFlowRef / prev 改走 LINE sampler 双线性（半分辨率光流 nearest 取样在
//   全分辨率下呈块状；uPrev 双线性让亚像素光流真正起作用）。
layout(location = 0) out vec4 outColor;

layout(binding = 0) uniform sampler2D uPrev;
layout(binding = 1) uniform sampler2D uCur;
layout(binding = 2) uniform sampler2D uFlowRef;   // ifnet: 图 F（双向流）；否则块匹流
layout(binding = 8) uniform sampler2D uMaskRes;   // ifnet: 图 M（mask + 残差）
layout(binding = 7, std430) readonly buffer Aux { uint acc[12]; };  // acc[6..8] = 标量 mean×65536（同一个值）

layout(push_constant) uniform PC {
  float t;
  int use_flow;
  int width;
  int height;
  float inv_width;
  float inv_height;
  int flow_div;
  int pad;   // 0=无XMX块匹配 1=XMX块匹配 2=IFRNet
  int mean_cand;  // [XMX_MEANCAND] 1=小位移早退走均值候选（默认 1；=0 回旧 cur 早退）
  int rife;  // [rife-gpu] 1=XMX_FG_BACKEND=rife_gpu：pad==2 走 RIFE flow+mask 纯 mask blend（无 res/A1/A3）
  // [ui-ghost] rife 分支的静态高频 UI 守卫（XMX_RIFE_UI_GUARD=1 才生效；默认 0=关）
  int ui_guard;
  float ui_thr;   // max|cur(p)-prev(p)| 上限（帧差）
  float ui_hf;    // cur 的 4 邻域 max-abs 梯度下限（高频门）
  float ui_wd;    // 两向 warp 色差 max|w0-w1| 下限（流量不可信门）
  // 画质 A1–A3 已固化在下面的 pad==2 分支里（A5 mask_sharp 从未启用，已删除）。
} pc;

vec3 sampleAt(sampler2D s, vec2 p, ivec2 maxp) {
  ivec2 ip = clamp(ivec2(floor(p)), ivec2(0), maxp);
  return texelFetch(s, ip, 0).rgb;
}

void main() {
  ivec2 p = ivec2(gl_FragCoord.xy);
  ivec2 maxp = ivec2(pc.width - 1, pc.height - 1);
  vec3 cur = texelFetch(uCur, clamp(p, ivec2(0), maxp), 0).rgb;

  if (pc.use_flow == 0) {
    outColor = vec4(cur, 1.0);
    return;
  }

  // ---- IFRNet 合成：双向流 warp + mask 混合 + 残差（+ 固化的 A1/A2/A3 画质）----
  if (pc.pad == 2) {
    // 网络输出图（112x64 网格）按全屏 uv 采样（硬件双线性放大）
    vec2 uv = gl_FragCoord.xy / vec2(pc.width, pc.height);
    vec4 fl = texture(uFlowRef, uv);    // xy = flow0(imgt→img0)，zw = flow1（全分辨率像素）
    // [rife-gpu]/[rife-npu] XMX_FG_BACKEND=rife_gpu|rife_npu：RIFE 4.15 lite flow+mask → 全分辨率 warp。
    //   GPU 档网格 288×160，NPU 档网格 128×256（H=128 W=256）。本分支不含任何网格常数：
    //   flow 已是全分辨率像素单位（npuout 按 flow_nw_/flow_nh_ 乘了 src_w/NW、src_h/NH），
    //   flow/mask 图本身是 NW×NH 的 RGBA16F → 下面的 uv 双线性采样自动按当前网格放大。
    //   纯 mask blend：out = m*warp(prev,p+flow0) + (1-m)*warp(cur,p+flow1)，clip；
    //   没有 residual → 不做 A1 clamp；不做 A3 早退（实验：pure 32.416 vs shader 31.167 dB）。
    //   t≠.5：flow0×2t、flow1×2(1−t)，mask logit + ln((1−t)/t)（A2 odds；网络永远喂 t=.5）。
    if (pc.rife != 0) {
      float tt = clamp(pc.t, 0.05, 0.95);
      vec2 fk = vec2(clamp(tt * 2.0, 0.0, 4.0), clamp((1.0 - tt) * 2.0, 0.0, 4.0));
      // [qpatch] RIFE 4.15 lite 的 mask 在 14-case t=.5 基准上没有信息量（与「哪个 warp 更准」
      //   的逐像素相关性 ≈ 0）：常数先验 0.58*w0+0.42*w1 = 30.948 dB / Canny 6.418，
      //   基线 mask blend = 30.231 / 6.882。见 QPATCH_EXP.md。改用常数 m0=0.58（不再读 mask 图，
      //   省一次 uMaskRes 采样）；下面的 A2 odds 规则照旧把这个先验映射到 t≠.5。
      float m = 0.58;
      // [opt-audit] A2 mask odds reweight without log/exp:
      // m' = odds'/(1+odds'), odds' = (m/(1-m))*((1-t)/t)
      //    = m*(1-t) / (m*(1-t) + (1-m)*t)   (exact identity; denom >= min(t,1-t) >= 0.05)
      m = (m * (1.0 - tt)) / (m * (1.0 - tt) + (1.0 - m) * tt);
      vec3 w0 = texture(uPrev, (gl_FragCoord.xy + fl.xy * fk.x) * vec2(pc.inv_width, pc.inv_height)).rgb;
      vec3 w1 = texture(uCur, (gl_FragCoord.xy + fl.zw * fk.y) * vec2(pc.inv_width, pc.inv_height)).rgb;
      vec3 cmix = clamp(m * w0 + (1.0 - m) * w1, 0.0, 1.0);
      // [ui-ghost] 静态高频 UI 守卫（默认关，XMX_RIFE_UI_GUARD=1 开）：
      //   与 IFRNet 的 A3 不同，这里只守同时满足三条的像素：
      //   (1) 同位帧差很小（max-abs <= ui_thr）：两帧同位几乎一样，多半是静止叠加层；
      //   (2) 4 邻域高频 >= ui_hf：有文字/描边级细节（平滑区不动，避免扫掉旋转/缩放的混叠纹理）；
      //   (3) 网络给出的两向 warp 颜色互相打架 max|w0-w1| >= ui_wd：该处 flow 不可信。
      //   命中 → 直接输出 cur（不经过 mask/odds blend）。见 UI_GHOST.md 的消融数字。
      if (pc.ui_guard != 0) {
        vec3 prevHere = texelFetch(uPrev, clamp(p, ivec2(0), maxp), 0).rgb;
        float d3 = max(max(abs(cur.r - prevHere.r), abs(cur.g - prevHere.g)), abs(cur.b - prevHere.b));
        if (d3 <= pc.ui_thr) {
          // [opt-audit] evaluate the cheap register-only wd gate BEFORE the 4 texelFetches.
          // (A && B) order is free to swap → identical decision, but the 4 neighbor loads are
          // skipped whenever wd < ui_wd (UI_GHOST: ~2/3 of d3-passing UI pixels).
          float wd = max(max(abs(w0.r - w1.r), abs(w0.g - w1.g)), abs(w0.b - w1.b));
          if (wd >= pc.ui_wd) {
            float hf = 0.0;
            ivec2 q;
            q = clamp(p + ivec2( 1,  0), ivec2(0), maxp); { vec3 c1 = texelFetch(uCur, q, 0).rgb; hf = max(hf, max(max(abs(cur.r - c1.r), abs(cur.g - c1.g)), abs(cur.b - c1.b))); }
            q = clamp(p + ivec2(-1,  0), ivec2(0), maxp); { vec3 c1 = texelFetch(uCur, q, 0).rgb; hf = max(hf, max(max(abs(cur.r - c1.r), abs(cur.g - c1.g)), abs(cur.b - c1.b))); }
            q = clamp(p + ivec2( 0,  1), ivec2(0), maxp); { vec3 c1 = texelFetch(uCur, q, 0).rgb; hf = max(hf, max(max(abs(cur.r - c1.r), abs(cur.g - c1.g)), abs(cur.b - c1.b))); }
            q = clamp(p + ivec2( 0, -1), ivec2(0), maxp); { vec3 c1 = texelFetch(uCur, q, 0).rgb; hf = max(hf, max(max(abs(cur.r - c1.r), abs(cur.g - c1.g)), abs(cur.b - c1.b))); }
            if (hf >= pc.ui_hf) cmix = cur;
          }
        }
      }
      outColor = vec4(cmix, 1.0);
      return;
    }
    vec4 mr = texture(uMaskRes, uv);    // x = mask，yzw = res（仅 IFRNet 分支用）
    // 网络 embt 通道权重全 0（惰性）→ 输出永远等价于 t=0.5 的中间帧。
    // 目标时间 t 的两向流从 t=0.5 的流场按匀速线性缩放：flow0(t)=flow0(.5)*2t，
    // flow1(t)=flow1(.5)*2(1-t)。
    float tt = clamp(pc.t, 0.05, 0.95);
    vec2 fk = vec2(clamp(tt * 2.0, 0.0, 4.0), clamp((1.0 - tt) * 2.0, 0.0, 4.0));

    // A3 静态区/零流早退（固定开启）：和上一帧几乎一样（HUD/文字/UI/静态画面）
    //   或两向光流都几乎为 0 → 直接输出当前帧（不 warp、不加 res，修静止区发虚 + res 微闪）。
    //   diff 阈值 0.003（≈0.76/255 每通道）：0.010（块匹配分支的阈值）在平移 GT 上会误触发 0.52%
    //   的平滑区、−0.12 dB；0.003 只误触发 0.02%、−0.004 dB。带 TAA 抖动的静态区由 flow<0.5px 兜底。
    {
      vec3 prevHere = texelFetch(uPrev, clamp(p, ivec2(0), maxp), 0).rgb;
      float diff = length(cur - prevHere);
      float flowPx = max(length(fl.xy * fk.x), length(fl.zw * fk.y));
      if (diff <= 0.003) {
        outColor = vec4(cur, 1.0);
        return;
      }
      if (flowPx < 0.5) {
        // [XMX_MEANCAND] 小位移早退：t=.5 时用同位置均值 (prev+cur)/2 替代 cur，t 任意时
        // 用时间线性混合 (1-t)*prev(p)+t*cur(p)（匀速线性运动下它就是正确的中间帧）。
        if (pc.mean_cand != 0) {
          outColor = vec4(mix(prevHere, cur, tt), 1.0);
          return;
        }
        outColor = vec4(cur, 1.0);
        return;
      }
    }
    // warp：img(p + flow)。参考 align_corners=True 的坐标 x 对应 texel 中心 (x+0.5)/W；
    // gl_FragCoord.xy 已经是像素中心 (p+0.5) → 直接加 flow 即正确。
    // （之前用 vec2(p)+flow 少了 0.5 texel → 整幅采样偏半像素，静止画面也会被糊。）
    vec3 w0 = texture(uPrev, (gl_FragCoord.xy + fl.xy * fk.x) * vec2(pc.inv_width, pc.inv_height)).rgb;
    vec3 w1 = texture(uCur, (gl_FragCoord.xy + fl.zw * fk.y) * vec2(pc.inv_width, pc.inv_height)).rgb;
    // 这里 warp 的是全彩原图（不是减了 mean 的特征），因此不需要再加 mean：
    // 参考是 mask*warp(img0-mean) + (1-mask)*warp(img1-mean) + mean + res，
    // 而 warp 线性、mask+(1-mask)=1 → 等于 mask*warp(img0) + (1-mask)*warp(img1) + res。
    // （之前多加了 mean → 画面整体偏白。）
    // A2 mask odds 按 t 重加权（固定开启）：mask 是 t=0.5 的网络输出，
    //   目标 t 的 prev 权重应乘 odds((1-t)/t) → logit' = logit + ln((1-t)/t)。t=.5 恒等。
    float m = mr.x;
    {
      // [opt-audit] same odds identity as the rife branch (no log/exp)
      m = (m * (1.0 - tt)) / (m * (1.0 - tt) + (1.0 - m) * tt);
    }
    vec3 base = m * w0 + (1.0 - m) * w1;
    vec3 imgt = base + mr.yzw;
    // A1 局部抗振铃 clamp（固定开启）：逐通道 clamp 到 [min(w0,w1), max(w0,w1)]
    //   （δ=0），去掉 res 的过冲/光晕/振铃。
    {
      vec3 lo = min(w0, w1);
      vec3 hi = max(w0, w1);
      imgt = clamp(imgt, lo, hi);
    }
    outColor = vec4(clamp(imgt, 0.0, 1.0), 1.0);
    return;
  }

  // 1) 静止区域保护：和上一帧同一位置几乎一样，说明这里没有运动（多半是 HUD/UI/文字）
  vec3 prevHere = sampleAt(uPrev, vec2(p), maxp);
  float diff = length(cur - prevHere);
  float moving = smoothstep(0.010, 0.030, diff);   // 0 = 静止，1 = 明显运动
  if (moving <= 0.0) {
    outColor = vec4(cur, 1.0);   // 与末端 mix(1.0, a, moving) 完全等价，省 3 次采样
    return;
  }

  // 半分辨率光流图（uFlowRef）的 normalized uv（LINEAR 双线性，消除块状）
  vec2 half_size_f = vec2((pc.width + pc.flow_div - 1) / pc.flow_div,
                          (pc.height + pc.flow_div - 1) / pc.flow_div);
  float fd = float(pc.flow_div);
  vec2 fuv = (vec2(p) / fd + 0.5) / half_size_f;

  vec4 fr = texture(uFlowRef, fuv);
  vec2 f = fr.xy;
  // XMX 空余行算出的「自身光流」(zw)：与平滑光流差得越多，说明这块光流越不可信 -> 少插
  vec2 self_f = fr.zw;
  float flow_dev = length(self_f - f);

  // prev 中对应位置（t 越接近 1，越靠近当前位置）—— 双线性采样
  vec2 prev_pos = vec2(p) + f * (1.0 - pc.t);
  // 采样坐标要落在 texel 中心：指数坐标 prev_pos 对应 uv = (prev_pos + 0.5)/W
  vec3 prev = texture(uPrev, (prev_pos + 0.5) * vec2(pc.inv_width, pc.inv_height)).rgb;

  // 3) 前后向一致性：在 prev_pos 处再取一次光流，看是否互逆
  vec2 fuv2 = (prev_pos / fd + 0.5) / half_size_f;
  vec2 f2 = texture(uFlowRef, fuv2).xy;
  float mag = length(f) + 0.5;
  float err = length(f2 + f) / mag;
  float w = clamp(exp(-2.5 * err), 0.0, 1.0);

  // 一致性差 -> 更靠当前帧
  float a = mix(pc.t, 1.0, (1.0 - w) * 0.5);

  // 2) 大位移保护：光流超过约 16 像素后，权重逐步压向当前帧
  a = max(a, clamp((length(f) - 16.0) / 48.0, 0.0, 0.85));

  // 光流自身不确定（块间不一致）-> 权重压向当前帧
  a = max(a, clamp(flow_dev * 0.5, 0.0, 0.6));

  // 静止区域完全不插值
  a = mix(1.0, a, moving);

  outColor = vec4(mix(prev, cur, a), 1.0);
}
