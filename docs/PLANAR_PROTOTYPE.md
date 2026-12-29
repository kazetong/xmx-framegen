# planar-opt 最终报告：通道优先（planar）+ 零 halo + 向量化加载卷积原型

> **历史快照（原文 GPU/XMX v3 时代，2026-12-16）** — 结论仅代表当时版本；**当前 = v9，见 `README.md` §一**。
> 本文旧默认/旧 exe 已过时：GPU/XMX v3 planar 原型：不合并；当前默认 v9。保留作证据，勿按本文配当前版本。
> 主项目采用 split-K 9.0ms；本路线最佳 v8=8.61ms 仅存档（旧文引用的 9.6ms 是更早版本）。`xmx-framegen-planar` 副本与文中
> `--project xmx-framegen-planar` 命令已不可用。

> 结论（2026-12-16 00:46 收尾）：**最佳版本 v8 = 8.61 ms/推理**（--repeat 3 中位 8.61 / 8.47 / 8.88，
> 单次最好 7.83）；同期 control（xmx-framegen-bench，--repeat 3）**33.69 ms** → **-74.4% / 3.91×**。
> 主项目最终采用 split-K 版（9.0ms，已过 verifier 数值验证）；**本 planar 原型作为并行路线保留，不合并**。
> 代码状态：xmx-framegen-planar v8（kT=2，见文末文件清单）；本报告 = 详细交接。
>
> 关键前提：本副本同时修了 3 个正确性问题（encoder in-place race、ftC=prevUp-4、warp f0/f1 的 +c），
> 否则数值对比会被这些 bug 淹没（详见 §3）。

## 1. 结果

`py310\python\python.exe tools\gpu_bench.py --project xmx-framegen-planar --label planar-N`
（同一副本、同一 dump 代码、同一时段；基线本身有漂移，看相对值）。

| 版本 | 总 ms | prep | enc | dec4 | dec3 | dec2 | dec1 | out | 说明 |
|---|---|---|---|---|---|---|---|---|---|
| baseline（原版+仅加 dump） | 33.61 | 0.19 | 3.15 | 5.27 | 6.85 | 7.19 | 10.41 | 0.01 | 00:20 测 |
| v1 | 20.8–21.3 | 0.17 | 1.58 | 3.05 | 2.97 | 6.23 | 6.49 | 0.01 | planar + 2D tile + ColumnMajor A/B + C 常驻 + 双缓冲；标量 A/B |
| v3 | 11.63 | 0.20 | 1.09 | 1.49 | 1.26 | 3.16 | 3.73 | 0.01 | B 向量化（权重重排 f16vec4）+ 修 ftC + race 修复（n_off 修正后见 v4） |
| v4 | 11.73 / 11.81 | 0.33 | 0.94 | 1.02 | 1.94 | 3.12 | 3.54 | 0.05 | 修 B 的 n_off bug；重复两次逐 bit 相同 |
| v5 | 9.57 | 0.21 | 1.03 | 0.59 | 1.59 | 2.47 | 3.15 | 0.02 | 零 halo 布局 + mode0 A 向量读（对齐 f16vec4×2+q 选择） |
| v6 | 9.62 / 9.94 | 0.20 | 0.87 | 0.68 | 1.46 | 2.14 | 3.65 | 0.05 | 每级独立 tmp tensor（修 halo padding 被复用污染）；两次逐 bit 相同 |
| **v7** | **9.12** | 0.21 | 0.60 | 0.52 | 0.98 | 3.44 | 2.86 | 0.01 | convt A 向量化（2 标量读+奇偶选择）；flow/mask 与 v6 **逐 bit 相同** |
| **v7b**（重复） | **8.85** | 0.20 | 1.37 | 1.03 | 1.25 | 2.03 | 2.32 | 0.01 | 与 v7 的 flow/mask/tbuf dump **逐 bit 相同** |
| **v8** | **8.61（中位，repeat3）/ 7.83 单次** | 0.28 | 0.88 | 1.25 | 1.10 | 1.54 | 2.58 | 0.02 | **kT=2**：每个 workgroup 处理 2 个 tile（B 权重/coopMatLoad B/barrier 均摊）；flow/mask/tbuf 与 v7 **逐 bit 相同** |

（stage 计时噪声 ±0.3–0.5ms：同一版两次的分阶段分布差异很大，总耗时才是可信数。
v7 两次 9.12 / 8.85；v8 三次 8.61 / 8.47 / 8.88 → **中位 8.61**（单次另有 7.83 / 9.35 的
大幅漂移，看中位）。**同期 control（xmx-framegen-bench，--repeat 3）中位 33.69**
→ v8 8.61 = **-74.4%，3.91×**（-77% 按 7.83 的最好一次）。）

## 2. 改了什么（全部在 xmx-framegen-planar 内）

### 2.1 数据布局：planar + 零 halo

所有 f16 特征张量改成：`off + c*npix + (y+1)*Wpad + (x+1)`，其中
`Wpad = ((W+7)&~7)+8`，`Hpad = H+2`，`npix = Wpad*Hpad`。
四周 padding 恒为 0：**buffer 创建后用 `vkCmdFillBuffer` 清零一次**，kernel 只写有效像素，
之后 padding 永远是 0 → 卷积读 A 一律不做边界判断，8 个连续 x 像素可以 16B 对齐向量读。

- `IfrTensors` 新增 `npad(W,H)`，所有 `alloc(N*W*H)` 改为 `alloc(N*npad(W,H))`
  （总 f16 2,912,960 ≈ 5.83MB/槽，10 槽 ≈ 58MB；原 3.75MB/槽）。
- 每张量尺寸只由自己的 (W,H) 决定；`off` 数值因此改变（不能沿用旧偏移表）。
- 重要坑：**同一块 buffer 不能给不同形状的张量复用**（v5 曾让 4 级 enc 共用一个 tmp 张量，
  上一轮深层的有效像素会污染浅层的 halo → f0_1 边界错，v6 改成 `f0_tmp[4]/f1_tmp[4]` 每级独立）。
  如果将来复用，必须在每次使用前清零 padding。

### 2.2 ifnet_conv.comp（完全重写，最终版 = v8）

- **2D tile + kT=2**：M=8 = 同一行内连续 8 个 x（`tx = tile % tilesX`, `ty = tile / tilesX`,
  `x0=tx*8`, `y0=ty`），总 tile 数 `nTiles = ceil(W/8)*H`；
  每个 workgroup 处理相邻 2 个 tile（`tile0 = 2*gl_WorkGroupID.x`, `tile1 = tile0+1`，
  tile 数奇数时第二个空转），grid = `ceil(nTiles/2) × ceil(Cout/16)`。
  B 的填充、`coopMatLoad(B)`、`barrier()` 都 2 tile 共用；`sA4[2][2][64]`、`sC[2][128]`，
  两个累加器 `C0/C1` 都常驻寄存器。
- **ColumnMajor** 的 A、B：
  - `A`: shared `f16vec4 sA4[2][64]`，列 kk 在 `[kk*4 .. kk*4+1]`（8 行；另 2 个 f16vec4 恒 0），
    `coopMatLoad(A, sA4[buf], 0, 4, ColumnMajor)`（stride 4 f16vec4 = 32B）。
  - `B`: shared `f16vec4 sBv[2][64]`，列 n = 4 个 f16vec4；`coopMatLoad(B, sBv[buf], 0, 4, ColumnMajor)`。
  - `C` 累加器**常驻寄存器**：循环前 `coopMatLoad(C, sC)` 一次（sC 先清 0），循环后 `coopMatStore` 一次。
- **双缓冲 sA4/sBv → 每 segment 只有 1 次 barrier**。
- **A 填充**（lane: `kk = lid & 15`, `h = lid >> 4`，处理列 kk 的第 4h..4h+3 行）：
  - mode 0（conv 3x3 s1）：`off = src_off + (c0+c)*npixS + (y0+dy+1)*Winpad + (x0+dx+1+r0)`；
    对齐读 `t4[off>>2]`、`t4[(off>>2)+1]`，`q = off&3`（0/1/2）做 4 选 1 的位移选择 →
    8 个连续像素（2 个 f16vec4）。**无边界分支**。
  - mode 1（convs2，步长 2）：4 个标量读；halo 保证越界=0。
  - mode 2（convt 4x4 s2 p1）：只有偶 sx 有效 → 每半列只有 2 个非零；`p=(kx+1)&1`，
    2 个连续标量读 + `(a,0,b,0)` / `(0,a,0,b)` 选择。
  - 权重/通道索引：mode 0/1 `c=k/9`（常量除），mode 2 `c=k>>4`。
- **B 填充**：重排后的权重（见 2.4），32 lane = 16 个 n × 2 个 8-f16 半段，
  每 lane 2 条 `f16vec4` 读 + 2 条写；**无边界判断/无循环**（K/Cout 补零）。
- 写回：`sC` → +bias → +res（planar halo 索引）→ PReLU → f16；
  `if (x < W)` 掩掉 2D tile 的尾部像素。

### 2.3 其它 shader：只改索引（math 不变）

- `ifnet_prep.comp`：mode 2 写 planar halo（`hai=(y+1)*Wpad+x+1`，`npix=Wpad*(NH+2)`）。
- `ifnet_warp.comp`：`sample4` 与所有读写用 halo 索引；**顺带修了 verifier 报的 wiring bug**：
  `f0/f1` warp 的 4ch 块偏移 `+ c*npix`；ft 窗口改为 `(base=PD.out, c0=4, Cft)`。
- `ifnet_out.comp`：`sampleFlow4` 与 out1/tail 读写用 halo 索引。
- `interp.frag` 未改（仍吃 RGBA16F 图 + mean）。

### 2.4 vk_renderer.cpp（除 dump 外的主要改动）

1. `IfrTensors::build`：halo 尺寸（2.1）+ `f0_tmp[4]/f1_tmp[4]`。
2. **encoder in-place race 修复**（重要）：原 `conv1(layer, dst, ...)` 后
   `conv1(layer+1, dst, now=dst)` → enc{N}_2 的 src==dst（3x3 跨 workgroup 无同步）。
   现：enc{N}_1 → `tmp_off[img][lvl]`（每级独立），enc{N}_2 → `f0_*/f1_*`，decoder 引用不变。
   实测：修前 v1 两次 dump flow 差 123px（f0_1 从 tile 126 之后整片错，像 wave 边界）；
   修后 v4/v6/v7 逐 bit 可复现。**baseline 的同处是竞态，只是那次碰巧没暴露**
   （verifier 的 f0_1 与 f64 真值 3.9e-6 也是碰巧；我修后同量级 3.7e-6）。
3. **权重重排**（一次性，init 时）：
   `IfrWLayer {w_off,b_off,p_off,Kpad,Cin,Cout,kind}` + `g_ifr_wlayers`；
   `[CoutPad×Kpad 行主序权重][bias CoutPad][slope CoutPad]`，`Kpad=(K+15)&~15`，
   `CoutPad=(Cout+15)&~15`；conv 行内 `k=c*9+rel`，convt 行内 `k=c*16+rel`；不足补 0。
   重排后释放原权重 buffer（`ifnet_weights_buf_` 改成重排 buffer；bias/slope 也在里面）。
4. **descriptor 新增 binding 10/11**（同一 buffer 的 f16vec4 视图）：
   - 10 = 权重 buffer（`WeightsV { f16vec4 w4[]; }`）
   - 11 = 张量池 buffer（`TensorsV { f16vec4 t4[]; }`）
   `b[12]`、`bindingCount=12`、storage buffer pool size 5*kSlots、`w[12]`、`vkUpdateDescriptorSets(...,12)`。
5. **清零**：tensor buffer 加 `TRANSFER_DST` usage；`CreateCommandObjects` 初始 c0 里
   对每个 slot `vkCmdFillBuffer(c0, ifnet_tensor_buf_[s], 0, VK_WHOLE_SIZE, 0)`。
6. **RecordIfnet**：
   - conv lambda 用 `g_ifr_wlayers[layerIdx]`（w_off/b_off/p_off 都变重排后值）；
     dispatch grid 改成 `tiles = ceil(W/8)*H`。
   - `ftC = prevUp - 4`（原 `CoutUp-4` 错，verifier 报的 bug a）。
   - warp push constant 语义改为 planar：`a1={ft_off(base), ft_c0, Cft, Cf}`，
     `a2={f0_off, f1_off, flow_off/out_cur, _}`，`a3[0]=prev_flow_off`；
     去掉了 `ft_off=PD.out+4` / `flow_per` / `prev_per` 这些 per 字段。
7. **dump（数值验证用）**：`BenchIfnet` 末尾，若环境变量 `IFNET_DUMP=<dir>`：
   copy flow/mask image → staging，copy 整个 tbuf → staging，写
   `ifnet_dump_flow.bin / mask.bin / tbuf.bin / aux.bin`。
   需要 image `TRANSFER_SRC`、tensor buffer `TRANSFER_SRC`（已加）。
   注意：dump 里 flow/mask 文件是 114688B（staging 开大了），真实图是前 57344B。

### 2.5 未改

- `build-mingw.ps1`：没有新增/改名 shader 文件 → 不用改。
- `src/ifrnet_layers.h`、`src/vk_renderer.h`、`src/main.cpp`、`interp.*`、`flow*` 等未改。
- prep 的 mean 仍是原版 `×255` 量化（**verifier 提到的 ×65536 精度修复没带进来**，
  bench 零输入看不出来；集成时请用 verifier 的版本）。

## 3. 数值验证（如何复现）

dump 由 `IFNET_DUMP` 触发；bench 的抓屏输入是空的 → img0/img1/aux 全 0（零输入对照，
仍能验 wiring/bias/PReLU/conv/流累加/warp）。

```powershell
$env:IFNET_DUMP='<workspace>\tmp\planar_dumps\vN'
py310\python\python.exe tools\gpu_bench.py --project xmx-framegen-planar --no-build --label planar-vN
```

脚本（在 `tmp\`）：

- `planar_compare.py A B`：两次 dump 的 flow/mask 逐元素对比（是否逐 bit 相同）。
- `planar_truth.py <dump>`：按 halo 偏移取 encoder 输出，与 **f64 真值**（用导出权重
  从零输入重算 encoder 8 层）比较；同时检查 f0_1/d3.out/d2.cat 的 padding 是否全 0。
- `make_verify_dump.py <planar dump> <verify-format dir>`：把 planar dump 转成
  `tools\verify_ifnet.py --gpu-dump` 的格式（flow/mask/aux + 解 halo 的 img0/img1 + meta）。
- `tmp\planar_dumps\base|v1..v7|v7b`：各版本 dump；`tmp\planar_backup\` 原始 shader+renderer；
  `tmp\planar_v2_src, planar_v6_src, planar_v7_src` 各阶段源码快照。

结果：

| 检查 | 结果 |
|---|---|
| v6 vs v6b、v6 vs v7 两次独立 run | flow/mask **100% 逐 bit 相同**（deterministic） |
| encoder f0_1/f1_1 vs f64 真值 | max 3.05e-5, mean 3.72e-6（= f16 累积噪声级；baseline 同量级） |
| encoder f0_2/3/4 vs f64 | mean 0.012 / 0.0087 / 0.0037（逐层 f16 噪声放大；≤ baseline 的 0.017/0.0096/0.0054） |
| padding（f0_1/d3.out/d2.cat 四边） | 全 0 |
| `verify_ifnet.py --sections 3 --gpu-dump tmp\planar_dumps\v7_verify` vs ExportNet(f16) | flow0 max 0.2130 mean 0.0237px；flow1 max 0.2005 mean 0.0231；mask max 9.8e-4 mean 1.84e-4；res max 3e-5 |
| 同工具 vs ExportNet(fp32) | flow0 max 0.175 → 我们已在 f16 噪声底 |
| 对照：verifier 的 ifnet_gpu_dump_fixed | flow0 max 3.14 mean 0.249 → 我们好 ~10×（那版仍带 ftC/sample4 问题） |

不能拿**原版 baseline 的 dump** 当 oracle：原版有 2 个 wiring bug（ftC、sample4 少 +c）
+ encoder race。planar 副本同时也修了这些；flow 数值请以 ExportNet 参考为准。

## 4. 集成注意事项（给 Lead）

1. **要么整套用，要么不用**：planar 布局约定贯穿 prep/warp/out/conv 与 `IfrTensors`
   尺寸（halo）—— 不能只拿 conv shader 去配旧 shader。若与 conv-opt 的 shader 二选一，
   此原型是另一条路线（可与 splitk 的 split-K 叠加，见下）。
2. **清零 + halo**：tensor buffer 必须创建时 `vkCmdFillBuffer` 全 0（每 slot），
   以后只写有效像素；不要跨形状复用（`f0_tmp[4]` 别合并）。
3. **权重 buffer 重排 + binding 10/11**：descriptor set layout / pool / writes 三处要同步。
   `Kpad` 在 shader 侧由 `(kAll+15)&~15` 推，`w_off` 传重排后的；`b_off/p_off` 也是。
4. **要带上的 bug 修复**（都是本副本已验证）：
   - `ftC = prevUp - 4`。
   - warp mode1 f0/f1 的 `+ c*npix`（我重写时自然修了）。
   - encoder enc{N}_2 不能再 in-place（给 tmp dst）。
   - verifier 的 prep mean ×65536 精度修复请一并带入（我未改）。
5. **可与 splitk 叠加**：planar 只改了「每个 workgroup 的计算/访存结构」，split-K 是并行度；
   合并时 spread 的 partial buffer 要沿用 planar halo 的 channel 偏移。
6. 若和 conv-opt 的增量优化合并：本版**没有**做 single-source 特化（`srcFor` 仍在）、
   没有 multi-tile/wg 复用 B；这两项加上还能再省。

## 5. 还值得做（按性价比）

1. **kT=4 / 动态 kT**：v8 的 kT=2 已省 ~1ms。可试 kT=4（需 4 个 C 累加器 + sC[4]）；
   或按 workgroup 数动态选 kT（dec4 只有 24–40 wg 时 kT=2 反而略差）。shared 现在 ~3.5KB/wg。
2. **single-source 特化**：多数层 `s1.x<0` → `so=pc.s0.x; cc=pc.s0.y+c`，去掉 `srcFor` 分支。
3. W=14/28 的 2D tile 尾部浪费 ~14%（28→32、14→16 列）；可考虑重叠/线性 tile 专门化。
4. 更激进：`GL_EXT_buffer_reference` + `VkDeviceAddress` 让 `coopMatLoad` 直接从全局读
   （halo 让地址对齐！）→ 连 shared 中转都省了；或按 16B 对齐做直接源地址。
5. dec4（7×4，只有 48 个 wg）仍受延迟限制 → 与 split-K 合并最有效。
6. convt 的 A 读可以升级成对齐 f16vec4 + q 选择（现在 2 个标量读；占 ~2ms 的层）。

## 6. 文件清单

- 改：`shaders/ifnet_conv.comp`（重写）、`shaders/ifnet_warp.comp`、`shaders/ifnet_prep.comp`、
  `shaders/ifnet_out.comp`、`src/vk_renderer.cpp`。
- 未改：`src/vk_renderer.h`、`src/ifrnet_layers.h`、`src/main.cpp`、`shaders/interp.*`、
  `shaders/flow*.comp`、`shaders/refine_xmx.comp`、`build-mingw.ps1`、`weights/*`、`config.ini`。
