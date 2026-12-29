#include "vk_renderer.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <utility>

#include "shaders_gen.h"
#include "ifrnet_layers.h"
#include "lowfps_cadence.h"

namespace {

constexpr uint32_t kFlowDiv = 2;            // 光流在半分辨率上算

// ---------------- IFRNet（XMX 全网络推理）布局 ----------------
// 网络输入网格 112x64（16:9，接近源画面比例），权重来自 weights/ifrnet_f16.bin
// 注意：这里只属于 **GPU ifnet 回退**；NPU 流网格是独立的运行期档位（见 kNpuFlowTiers）。
constexpr uint32_t kIfrNW = 112;
constexpr uint32_t kIfrNH = 64;

// ---------------- NPU 流网格档位（XMX_NPU_TIER）----------------
// 2026-12-19：QRES 评估胜出档先设 224×128（画质优先）；同日 09:40 按用户「降延迟/提流畅」方向
// 改为默认 **176×96**（LATENCY_MATRIX 8a：176/d3/immediate 真显 75.0ms vs 224 fifo 95.1；
// 176 infer 6.6 vs 224 8.9ms、CV 5.6% vs 6.7%）；224×128 仍可 XMX_NPU_TIER=224x128 选回；
// 112×64 = 旧行为。168×96 不可用（输入 168×96 → 输出 176×96，两套网格）。GPU ifnet 回退固定 112×64。
struct NpuFlowTier {
  const char* name;
  uint32_t w, h;
  const wchar_t* rel_model;  // 相对 exe 目录
};
constexpr NpuFlowTier kNpuFlowTiers[] = {
    {"112x64", 112, 64, L"weights\\npu\\ifrnet_out4_112x64.xml"},
    {"176x96", 176, 96, L"weights\\npu\\ifrnet_out4_176x96.xml"},
    {"224x128", 224, 128, L"weights\\npu\\ifrnet_out4_224x128.xml"},
};
// 2026-12-19 13:05（ZZZ 轻载 A/B）：默认改回 224×128（边缘 Canny −24.8%、PSNR +2.36dB）；
// 176×96 可 XMX_NPU_TIER=176x96 选（延迟略低 ~0.5ms）。
constexpr const char* kDefaultNpuFlowTier = "224x128";
// in/out 同网格；npuin/npuout 以 32 线程/workgroup 平铺，plane 必须是 32 的倍数。
static_assert(kNpuFlowTiers[0].w * kNpuFlowTiers[0].h % 32 == 0, "NPU tier plane % 32");
static_assert(kNpuFlowTiers[1].w * kNpuFlowTiers[1].h % 32 == 0, "NPU tier plane % 32");
static_assert(kNpuFlowTiers[2].w * kNpuFlowTiers[2].h % 32 == 0, "NPU tier plane % 32");

// 每槽张量池布局（f16 元素偏移）。张量布局 = (y*W + x)*per + ch，行主序。
struct IfrTensors {
  uint32_t total = 0;
  uint32_t img0 = 0, img1 = 0;                        // 3ch @ NW×NH
  uint32_t f0_1 = 0, f1_1 = 0, f0_2 = 0, f1_2 = 0,   // 32 @ 56×32
             f0_3 = 0, f1_3 = 0, f0_4 = 0, f1_4 = 0; // 48 @ 28×16 / 72 @ 14×8 / 96 @ 7×4
  uint32_t enc_tmp = 0;                               // encoder 第一层临时输出（避免 in-place 竞争）
  struct Dec {
    uint32_t cat = 0;    // 拼接张量（decoder 输入）
    uint32_t t_in = 0;   // convblock 首层输出（ResBlock 的 x）
    uint32_t t1 = 0, t2 = 0, t3 = 0, t4 = 0, t5 = 0;  // ResBlock 中间
    uint32_t out = 0;    // ConvTranspose 输出（含 raw 流 [0:4] + ft）
    uint32_t upf = 0;    // 累加流（4ch，供下一级 warp / out 头）
  } d[4];

  uint32_t alloc(uint32_t n) {
    uint32_t o = total;
    total += n;
    return o;
  }

  void build() {
    img0 = alloc(3 * kIfrNW * kIfrNH);
    img1 = alloc(3 * kIfrNW * kIfrNH);
    f0_1 = alloc(32 * 56 * 32);  f1_1 = alloc(32 * 56 * 32);
    f0_2 = alloc(48 * 28 * 16);  f1_2 = alloc(48 * 28 * 16);
    f0_3 = alloc(72 * 14 * 8);   f1_3 = alloc(72 * 14 * 8);
    f0_4 = alloc(96 * 7 * 4);    f1_4 = alloc(96 * 7 * 4);
    enc_tmp = alloc(32 * 56 * 32);  // encoder 第 1 层输出临时区（最大 56×32×32）
    // d4: 网格 7×4（28px），C=192，cat=193，ConvT 出 76 @ 14×8
    d[0].cat = alloc(193 * 7 * 4);   d[0].t_in = alloc(192 * 7 * 4);
    d[0].t1 = alloc(192 * 7 * 4);    d[0].t2 = alloc(32 * 7 * 4);
    d[0].t3 = alloc(192 * 7 * 4);    d[0].t4 = alloc(32 * 7 * 4);
    d[0].t5 = alloc(192 * 7 * 4);    d[0].out = alloc(76 * 14 * 8);
    // d3: 网格 14×8（112px），C=216，cat=220，ConvT 出 52 @ 28×16
    d[1].cat = alloc(220 * 14 * 8);  d[1].t_in = alloc(216 * 14 * 8);
    d[1].t1 = alloc(216 * 14 * 8);   d[1].t2 = alloc(32 * 14 * 8);
    d[1].t3 = alloc(216 * 14 * 8);   d[1].t4 = alloc(32 * 14 * 8);
    d[1].t5 = alloc(216 * 14 * 8);   d[1].out = alloc(52 * 28 * 16);
    d[1].upf = alloc(4 * 28 * 16);
    // d2: 网格 28×16（448px），C=144，cat=148，ConvT 出 36 @ 56×32
    d[2].cat = alloc(148 * 28 * 16); d[2].t_in = alloc(144 * 28 * 16);
    d[2].t1 = alloc(144 * 28 * 16);  d[2].t2 = alloc(32 * 28 * 16);
    d[2].t3 = alloc(144 * 28 * 16);  d[2].t4 = alloc(32 * 28 * 16);
    d[2].t5 = alloc(144 * 28 * 16);  d[2].out = alloc(36 * 56 * 32);
    d[2].upf = alloc(4 * 56 * 32);
    // d1: 网格 56×32（1792px），C=96，cat=100，ConvT 出 8 @ 112×64
    d[3].cat = alloc(100 * 56 * 32); d[3].t_in = alloc(96 * 56 * 32);
    d[3].t1 = alloc(96 * 56 * 32);   d[3].t2 = alloc(32 * 56 * 32);
    d[3].t3 = alloc(96 * 56 * 32);   d[3].t4 = alloc(32 * 56 * 32);
    d[3].t5 = alloc(96 * 56 * 32);   d[3].out = alloc(8 * kIfrNW * kIfrNH);
    // 对齐到 16 元素（VK WHOLE_SIZE 描述符与后续分配友好）
    total = (total + 15u) & ~15u;
  }
};

// ifnet 各 shader 的 push constant（与 GLSL ivec4 布局二进制兼容）
struct IfrConvPC {
  int32_t a0[4];   // w_off, b_off, p_off, dst_off
  int32_t s0[4];   // off, c0, cn, per
  int32_t s1[4];
  int32_t s2[4];
  int32_t a1[4];   // Cin, Cout, W, H
  int32_t a2[4];   // mode, Win, Hin, S（split-K 份数；0/1 = 不拆）
  int32_t a3[4];   // res_off, res_per, 0, 0
};
// split-K 归约 shader 的 push constant（复用同一 128B push range 的前 32B）
struct IfrSplitPC {
  int32_t a0[4];   // npix, Cout, S, bias_off
  int32_t a1[4];   // p_off, dst_off, res_off, res_per
};
struct IfrPrepPC {
  int32_t a0[4];   // mode, NW, NH, img0_off
  int32_t a1[4];   // img1_off, 0, 0, 0
};
struct IfrWarpPC {
  int32_t a0[4];   // mode, W, H, dst_off
  int32_t a1[4];   // ft_off, ft_per, f0_off, f0_per
  int32_t a2[4];   // f1_off, f1_per, flow_off/out_cur, per
  int32_t a3[4];   // mode2: prev_flow_off, prev_flow_per; mode1: Cft, Cf
  float embt;
};
struct IfrOutPC {
  int32_t a0[4];   // out1_off, out1_per, upf2_off, 0
  int32_t a1[4];   // NW, NH, src_w, src_h
};
// NPU 桥 shader 的 push constant（与 GLSL ivec4 布局一致）
struct IfrNpuInPC {
  int32_t a0[4];   // NW, NH, img0_off, img1_off（float 元素偏移）
};
struct IfrNpuOutPC {
  int32_t a0[4];   // NW, NH, src_w, src_h
  int32_t a1[4];   // flow0_off, flow1_off, mask_off, res_off（float 元素偏移）
};

// IFRNet 张量池布局（编译期常量，一次构建）
const IfrTensors& ifr_tensors() {
  static IfrTensors t;
  if (t.total == 0) t.build();
  return t;
}

// ---- split-K ----
// f32 部分和 buffer 容量（每槽，元素数）：最大单份 = dec1_in/rb 的 1792*96 = 172032
// （f32 = 688KB），按最多 4 份算 = 688128 个 f32 = 2.75MB / 槽。
constexpr uint32_t kSplitKMaxFloats = 4u * 172032u;

// 默认 split-K 表（v4 内核标定）：按 kIfrLayers 下标（36 层）给 S，0/1 = 不拆。
// 只拆 wg 少 / K 链长的延迟受限层；dec2 全段（吞吐已饱和，拆了不变快）、
// enc1_1/enc1_2、dec1_rb2/rb4 保持 S=0。
constexpr uint8_t kSplitKDefault[36] = {
    /*  0 enc1_1 */ 0, /*  1 enc1_2 */ 0, /*  2 enc2_1 */ 2, /*  3 enc2_2 */ 2,
    /*  4 enc3_1 */ 2, /*  5 enc3_2 */ 4, /*  6 enc4_1 */ 4, /*  7 enc4_2 */ 4,
    /*  8 dec4_in */ 8, /*  9 dec4_rb1 */ 8, /* 10 dec4_rb2 */ 2, /* 11 dec4_rb3 */ 8,
    /* 12 dec4_rb4 */ 2, /* 13 dec4_rb5 */ 8, /* 14 dec4_up */ 8,
    /* 15 dec3_in */ 8, /* 16 dec3_rb1 */ 8, /* 17 dec3_rb2 */ 2, /* 18 dec3_rb3 */ 8,
    /* 19 dec3_rb4 */ 2, /* 20 dec3_rb5 */ 8, /* 21 dec3_up */ 6,
    /* 22 dec2_in */ 0, /* 23 dec2_rb1 */ 0, /* 24 dec2_rb2 */ 0, /* 25 dec2_rb3 */ 0,
    /* 26 dec2_rb4 */ 0, /* 27 dec2_rb5 */ 0, /* 28 dec2_up */ 0,
    /* 29 dec1_in */ 4, /* 30 dec1_rb1 */ 4, /* 31 dec1_rb2 */ 0, /* 32 dec1_rb3 */ 4,
    /* 33 dec1_rb4 */ 0, /* 34 dec1_rb5 */ 4, /* 35 dec1_up */ 3,
};

// 画质 A 档（A1 抗振铃 clamp + A2 mask 按 t 重加权 + A3 静态/零流早退）已固化在
// shaders/interp.frag 的 pad==2 分支里；A5 mask 对比拉伸从未启用，已删除。

}  // namespace

namespace {

static_assert(sizeof(PushConstants) <= 128, "push constant 超限");

const char* vk_result_name(VkResult r) {
  switch (r) {
    case VK_SUCCESS: return "VK_SUCCESS";
    case VK_NOT_READY: return "VK_NOT_READY";
    case VK_TIMEOUT: return "VK_TIMEOUT";
    case VK_ERROR_OUT_OF_HOST_MEMORY: return "OUT_OF_HOST_MEMORY";
    case VK_ERROR_OUT_OF_DEVICE_MEMORY: return "OUT_OF_DEVICE_MEMORY";
    case VK_ERROR_INITIALIZATION_FAILED: return "INITIALIZATION_FAILED";
    case VK_ERROR_DEVICE_LOST: return "DEVICE_LOST";
    case VK_ERROR_SURFACE_LOST_KHR: return "SURFACE_LOST";
    case VK_ERROR_OUT_OF_DATE_KHR: return "OUT_OF_DATE";
    case VK_ERROR_FEATURE_NOT_PRESENT: return "FEATURE_NOT_PRESENT";
    default: return "VK_ERROR_OTHER";
  }
}

}  // namespace

Renderer::~Renderer() { Shutdown(); }

VkShaderModule Renderer::MakeModule(const uint8_t* code, size_t size) {
  VkShaderModuleCreateInfo ci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
  ci.codeSize = size;
  ci.pCode = reinterpret_cast<const uint32_t*>(code);
  VkShaderModule m = VK_NULL_HANDLE;
  if (vkCreateShaderModule(device_, &ci, nullptr, &m) != VK_SUCCESS) {
    Logf("[vk] 创建 shader module 失败 (size=%zu)", size);
    return VK_NULL_HANDLE;
  }
  return m;
}

uint32_t Renderer::FindHostVisibleMemory(uint32_t type_bits, VkMemoryPropertyFlags want) {
  VkPhysicalDeviceMemoryProperties mp{};
  vkGetPhysicalDeviceMemoryProperties(physical_device_, &mp);
  for (uint32_t i = 0; i < mp.memoryTypeCount; ++i) {
    if ((type_bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & want) == want) return i;
  }
  return UINT32_MAX;
}

void Renderer::TransitionImage(VkCommandBuffer cmd, VkImage img, VkImageLayout from,
                               VkImageLayout to, VkAccessFlags src, VkAccessFlags dst,
                               VkPipelineStageFlags src_stage, VkPipelineStageFlags dst_stage) {
  VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
  b.oldLayout = from;
  b.newLayout = to;
  b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  b.image = img;
  b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  b.srcAccessMask = src;
  b.dstAccessMask = dst;
  vkCmdPipelineBarrier(cmd, src_stage, dst_stage, 0, 0, nullptr, 0, nullptr, 1, &b);
}

// ---------------------------------------------------------------- instance

bool Renderer::CreateInstance() {
  VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
  app.pApplicationName = "xmx-framegen";
  app.apiVersion = VK_API_VERSION_1_3;

  const char* exts[] = {VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_WIN32_SURFACE_EXTENSION_NAME,
                        VK_KHR_EXTERNAL_MEMORY_CAPABILITIES_EXTENSION_NAME};

  VkInstanceCreateInfo ci{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
  ci.pApplicationInfo = &app;
  ci.enabledExtensionCount = 3;
  ci.ppEnabledExtensionNames = exts;

  VkResult r = vkCreateInstance(&ci, nullptr, &instance_);
  if (r != VK_SUCCESS) {
    Logf("[vk] vkCreateInstance 失败: %s", vk_result_name(r));
    return false;
  }

  // 通过 loader 的 vkGetInstanceProcAddr 解析扩展入口。
  // 系统自带的 vulkan-1.dll 未必导出 cooperative matrix 等新符号，
  // 但 vkGetInstanceProcAddr 一定能把它们取出来。
  auto gipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(
      reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"vulkan-1.dll"), "vkGetInstanceProcAddr")));
  if (!gipa) {
    Logf("[vk] 取不到 vkGetInstanceProcAddr");
    return false;
  }
  pfn_get_handle_props_ = reinterpret_cast<PFN_vkGetMemoryWin32HandlePropertiesKHR>(
      gipa(instance_, "vkGetMemoryWin32HandlePropertiesKHR"));
  pfn_get_coop_props_ = reinterpret_cast<PFN_vkGetPhysicalDeviceCooperativeMatrixPropertiesKHR>(
      gipa(instance_, "vkGetPhysicalDeviceCooperativeMatrixPropertiesKHR"));
  Logf("[vk] 扩展入口: handleProps=%s coopProps=%s",
       pfn_get_handle_props_ ? "ok" : "null", pfn_get_coop_props_ ? "ok" : "null");
  return true;
}

bool Renderer::PickPhysicalDevice() {
  uint32_t n = 0;
  vkEnumeratePhysicalDevices(instance_, &n, nullptr);
  if (n == 0) {
    Logf("[vk] 没有 Vulkan 设备");
    return false;
  }
  std::vector<VkPhysicalDevice> devs(n);
  vkEnumeratePhysicalDevices(instance_, &n, devs.data());

  int best = -1, best_score = -1;
  for (uint32_t i = 0; i < n; ++i) {
    VkPhysicalDeviceProperties p{};
    vkGetPhysicalDeviceProperties(devs[i], &p);

    VkPhysicalDeviceIDProperties id{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
    VkPhysicalDeviceProperties2 p2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
    p2.pNext = &id;
    vkGetPhysicalDeviceProperties2(devs[i], &p2);

    // 必须和 DXGI 采集端是同一块 GPU（LUID 一致），共享内存才能导入
    const bool luid_match = std::memcmp(id.deviceLUID, &luid_, sizeof(luid_)) == 0;
    int score = (luid_match ? 100 : 0) + (p.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ? 10 : 0);
    Logf("[vk] 设备 %u: %s (LUID match=%d, api=%u.%u.%u)", i, p.deviceName, luid_match,
         VK_API_VERSION_MAJOR(p.apiVersion), VK_API_VERSION_MINOR(p.apiVersion),
         VK_API_VERSION_PATCH(p.apiVersion));
    if (score > best_score) {
      best_score = score;
      best = static_cast<int>(i);
    }
  }
  if (best < 0 || best_score < 100) {
    Logf("[vk] 找不到与 DXGI 适配器 LUID 匹配的 Vulkan 设备");
    return false;
  }
  physical_device_ = devs[best];

  VkPhysicalDeviceProperties p{};
  vkGetPhysicalDeviceProperties(physical_device_, &p);
  Logf("[vk] 选中: %s", p.deviceName);
  return true;
}

bool Renderer::CheckXmxSupport() {
  xmx_f16_acc_ = false;
  uint32_t count = 0;
  vkEnumerateDeviceExtensionProperties(physical_device_, nullptr, &count, nullptr);
  std::vector<VkExtensionProperties> exts(count);
  vkEnumerateDeviceExtensionProperties(physical_device_, nullptr, &count, exts.data());

  bool has_coop = false;
  for (auto& e : exts) {
    if (std::strcmp(e.extensionName, VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME) == 0) has_coop = true;
  }
  if (!has_coop) {
    Logf("[vk] 设备不支持 VK_KHR_cooperative_matrix -> 走非 XMX 路径");
    return false;
  }

  VkPhysicalDeviceCooperativeMatrixFeaturesKHR cm{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_FEATURES_KHR};
  VkPhysicalDeviceFeatures2 f2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
  f2.pNext = &cm;
  vkGetPhysicalDeviceFeatures2(physical_device_, &f2);

  if (!cm.cooperativeMatrix) {
    Logf("[vk] cooperativeMatrix = false");
    return false;
  }

  // 确认存在 16x16x16 的 float16 配置（XMX 的主力形状）
  if (!pfn_get_coop_props_) {
    Logf("[vk] 取不到 vkGetPhysicalDeviceCooperativeMatrixPropertiesKHR");
    return false;
  }
  uint32_t pc = 0;
  pfn_get_coop_props_(physical_device_, &pc, nullptr);
  std::vector<VkCooperativeMatrixPropertiesKHR> props(pc,
      VkCooperativeMatrixPropertiesKHR{VK_STRUCTURE_TYPE_COOPERATIVE_MATRIX_PROPERTIES_KHR});
  if (pc > 0) pfn_get_coop_props_(physical_device_, &pc, props.data());
  for (auto& q : props) {
    Logf("[vk] coop 形状: M=%u N=%u K=%u A=%d B=%d C=%d scope=%d sat=%d",
         q.MSize, q.NSize, q.KSize, (int)q.AType, (int)q.BType, (int)q.CType,
         (int)q.scope, (int)q.saturatingAccumulation);
  }
  // Intel Xe2 实际给出的是 M=8 N=16 K=16 f16（实测），不是 16x16x16。
  // refine_xmx / ifnet_conv 用 f16 累加器（C=f16），需要该形状存在。
  bool found = false;
  for (auto& p : props) {
    if (p.MSize == 8 && p.NSize == 16 && p.KSize == 16 &&
        p.AType == VK_COMPONENT_TYPE_FLOAT16_KHR && p.BType == VK_COMPONENT_TYPE_FLOAT16_KHR) {
      if (!found) {
        Logf("[vk] 找到 XMX 形状 8x16x16 f16 (C=%s)",
             p.CType == VK_COMPONENT_TYPE_FLOAT16_KHR ? "f16" : "f32");
      }
      found = true;
      if (p.CType == VK_COMPONENT_TYPE_FLOAT16_KHR) xmx_f16_acc_ = true;
    }
  }
  if (found) {
    Logf("[vk] f16 累加器形状（coopmat C=f16）: %s", xmx_f16_acc_ ? "可用" : "不可用（ifnet 将回退）");
    return true;
  }
  Logf("[vk] 没有 8x16x16 f16 配置（共 %u 个），XMX 路径关闭", pc);
  return false;
}

bool Renderer::CreateDevice() {
  // [re9-degrade v11.5] 全局队列优先级实验（VK_KHR_global_priority）：
  //   GPU 99% 被游戏占满时默认 MEDIUM 的 compute 队列 CB1wait 30–44ms（npuin GPU 仅 ~0.1ms）。
  //   HIGH 优先级队列可能让我们的小提交先被调度。env XMX_VK_PRIORITY=high（默认）/medium（关）。
  //   本机 vulkaninfo：VK_KHR_global_priority rev1、VK_EXT_global_priority rev2、globalPriorityQuery=true。
  bool has_gp = false;
  {
    uint32_t ngp = 0;
    vkEnumerateDeviceExtensionProperties(physical_device_, nullptr, &ngp, nullptr);
    std::vector<VkExtensionProperties> gpe(ngp);
    vkEnumerateDeviceExtensionProperties(physical_device_, nullptr, &ngp, gpe.data());
    for (auto& e : gpe)
      if (std::strcmp(e.extensionName, VK_KHR_GLOBAL_PRIORITY_EXTENSION_NAME) == 0) has_gp = true;
  }
  const char* prio_env = std::getenv("XMX_VK_PRIORITY");
  // [v11.5] HIGH 实测对 CB1wait 没帮助（40.44ms 不变）→ 不默认开，仅保留 env A/B。
  const bool want_high_prio = has_gp && prio_env && std::strcmp(prio_env, "high") == 0;
  bool gp_high_main = false, gp_high_present = false;
  if (has_gp) {
    uint32_t ngqf = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(physical_device_, &ngqf, nullptr);
    std::vector<VkQueueFamilyProperties2> qfp(ngqf);
    std::vector<VkQueueFamilyGlobalPriorityPropertiesKHR> gpp(ngqf);
    for (uint32_t i = 0; i < ngqf; ++i) {
      gpp[i] = VkQueueFamilyGlobalPriorityPropertiesKHR{
          VK_STRUCTURE_TYPE_QUEUE_FAMILY_GLOBAL_PRIORITY_PROPERTIES_KHR};
      qfp[i] = VkQueueFamilyProperties2{VK_STRUCTURE_TYPE_QUEUE_FAMILY_PROPERTIES_2};
      qfp[i].pNext = &gpp[i];
    }
    vkGetPhysicalDeviceQueueFamilyProperties2(physical_device_, &ngqf, qfp.data());
    auto fam_has_high = [&](uint32_t fam) -> bool {
      if (fam >= ngqf) return false;
      for (uint32_t j = 0; j < gpp[fam].priorityCount && j < VK_MAX_GLOBAL_PRIORITY_SIZE; ++j)
        if (gpp[fam].priorities[j] == VK_QUEUE_GLOBAL_PRIORITY_HIGH_KHR) return true;
      return false;
    };
    gp_high_main = fam_has_high(queue_family_);
    gp_high_present = present_queue_on_ && fam_has_high(present_family_);
    Logf("[vk-prio] has_gp=%d family%u priorityCount=%u high=%d ; presentFamily=%u high=%d (want_high=%d)",
         has_gp ? 1 : 0, queue_family_, gpp[queue_family_].priorityCount, gp_high_main ? 1 : 0,
         present_family_, gp_high_present ? 1 : 0, want_high_prio ? 1 : 0);
  }
  const bool use_gp = want_high_prio && (gp_high_main || gp_high_present);
  float prio = 1.0f;
  VkDeviceQueueCreateInfo q{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
  q.queueFamilyIndex = queue_family_;
  q.queueCount = 1;
  q.pQueuePriorities = &prio;
  // [present-queue] 第二个 queue 给 present worker（XMX_PRESENT_QUEUE=1，默认开）：
  //   * 本机 graphics+compute family 0 的 queueCount=1 → 不能从同一 family 再拿一条；
  //   * 退回用另一个「支持 surface present」的 family（本机 family 1 compute-only，queueCount=4）
  //     的 queue 0。present 不要求 graphics 能力，只要求该 queue family 能 present 该 surface。
  //   * XMX_PRESENT_QUEUE=0 或没有可用 family → queueCount 仍是 1（旧行为）。
  float prio2 = 1.0f;
  VkDeviceQueueCreateInfo q2{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
  q2.queueFamilyIndex = present_queue_on_ ? present_family_ : queue_family_;
  q2.queueCount = 1;
  q2.pQueuePriorities = &prio2;
  VkDeviceQueueCreateInfo qcis[2] = {q, q2};

  std::vector<const char*> exts = {VK_KHR_SWAPCHAIN_EXTENSION_NAME,
                                   VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME,
                                   VK_KHR_EXTERNAL_MEMORY_EXTENSION_NAME};
  if (xmx_active_) exts.push_back(VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME);
  if (use_gp) exts.push_back(VK_KHR_GLOBAL_PRIORITY_EXTENSION_NAME);

  VkPhysicalDeviceShaderFloat16Int8Features f16{
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT16_INT8_FEATURES};
  f16.shaderFloat16 = VK_TRUE;
  f16.shaderInt8 = VK_TRUE;

  VkPhysicalDeviceCooperativeMatrixFeaturesKHR cm{
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_FEATURES_KHR};
  cm.cooperativeMatrix = VK_TRUE;
  cm.pNext = &f16;

  VkPhysicalDeviceFeatures2 f2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
  f2.pNext = xmx_active_ ? static_cast<void*>(&cm) : static_cast<void*>(&f16);

  VkPhysicalDeviceGlobalPriorityQueryFeaturesKHR gp_feat{
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GLOBAL_PRIORITY_QUERY_FEATURES_KHR};
  gp_feat.globalPriorityQuery = VK_TRUE;
  VkDeviceQueueGlobalPriorityCreateInfoKHR gp_q[2]{};
  if (use_gp) {
    gp_feat.pNext = f2.pNext;
    f2.pNext = &gp_feat;
    if (gp_high_main) {
      gp_q[0].sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_GLOBAL_PRIORITY_CREATE_INFO_KHR;
      gp_q[0].globalPriority = VK_QUEUE_GLOBAL_PRIORITY_HIGH_KHR;
      q.pNext = &gp_q[0];
    }
    if (present_queue_on_ && gp_high_present) {
      gp_q[1].sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_GLOBAL_PRIORITY_CREATE_INFO_KHR;
      gp_q[1].globalPriority = VK_QUEUE_GLOBAL_PRIORITY_HIGH_KHR;
      q2.pNext = &gp_q[1];
    }
  }

  VkDeviceCreateInfo ci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
  ci.queueCreateInfoCount = present_queue_on_ ? 2 : 1;
  ci.pQueueCreateInfos = qcis;
  ci.enabledExtensionCount = static_cast<uint32_t>(exts.size());
  ci.ppEnabledExtensionNames = exts.data();
  ci.pNext = &f2;

  VkResult r = vkCreateDevice(physical_device_, &ci, nullptr, &device_);
  if (r != VK_SUCCESS) {
    Logf("[vk] vkCreateDevice 失败: %s", vk_result_name(r));
    return false;
  }
  Logf("[vk-prio] global priority %s（main=%s present=%s；XMX_VK_PRIORITY=%s）",
       use_gp ? "HIGH" : "MEDIUM", gp_high_main && use_gp ? "HIGH" : "MEDIUM",
       present_queue_on_ && gp_high_present && use_gp ? "HIGH" : "MEDIUM",
       prio_env ? prio_env : "medium(默认；HIGH 需 XMX_VK_PRIORITY=high)");
  vkGetDeviceQueue(device_, queue_family_, 0, &queue_);
  if (present_queue_on_) {
    vkGetDeviceQueue(device_, present_family_, 0, &present_queue_);
    Logf("[present-queue] 独立 present 队列启用: submit/acquire = family %u queue0；present = family %u queue0（worker 单线程）",
         queue_family_, present_family_);
  } else {
    present_queue_ = VK_NULL_HANDLE;
    Logf("[present-queue] 关闭/回退: 单队列 queue_（family %u queue0）承载 submit+present，queue_mu_ 串行",
         queue_family_);
  }
  return true;
}

// ---------------------------------------------------------------- surface / swapchain

// [present-queue] 提前建 surface：选 present family 要 vkGetPhysicalDeviceSurfaceSupportKHR。
bool Renderer::CreateSurface() {
  if (surface_) return true;
  VkWin32SurfaceCreateInfoKHR sci{VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR};
  sci.hinstance = GetModuleHandleW(nullptr);
  sci.hwnd = hwnd_;
  VK_CHECK(vkCreateWin32SurfaceKHR(instance_, &sci, nullptr, &surface_));
  return true;
}

bool Renderer::CreateSwapchain() {
  if (!CreateSurface()) return false;

  VkBool32 supported = VK_FALSE;
  vkGetPhysicalDeviceSurfaceSupportKHR(physical_device_, queue_family_, surface_, &supported);
  if (!supported) {
    Logf("[vk] 该队列族不支持这个 surface 的 present");
    return false;
  }

  VkSurfaceCapabilitiesKHR caps{};
  vkGetPhysicalDeviceSurfaceCapabilitiesKHR(physical_device_, surface_, &caps);
  if (caps.currentExtent.width != UINT32_MAX) {
    extent_ = caps.currentExtent;
  } else {
    extent_ = {std::clamp<uint32_t>(width_, caps.minImageExtent.width, caps.maxImageExtent.width),
               std::clamp<uint32_t>(height_, caps.minImageExtent.height, caps.maxImageExtent.height)};
  }

  uint32_t fmt_count = 0;
  vkGetPhysicalDeviceSurfaceFormatsKHR(physical_device_, surface_, &fmt_count, nullptr);
  std::vector<VkSurfaceFormatKHR> fmts(fmt_count);
  vkGetPhysicalDeviceSurfaceFormatsKHR(physical_device_, surface_, &fmt_count, fmts.data());
  VkSurfaceFormatKHR chosen = fmts[0];
  for (auto& f : fmts) {
    if (f.format == VK_FORMAT_B8G8R8A8_UNORM &&
        f.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) {
      chosen = f;
      break;
    }
  }
  swap_format_ = chosen.format;

  uint32_t img_count = caps.minImageCount + 1;
  // 一次要连续呈现一对帧（1 张真实 + 最多 7 张合成：低帧分数节拍 frames≤8），尽量多留几张，
  // 减少 present 排队阻塞。8 张：60fps(2 帧/对)只占 2 张；20fps(6 帧/对)时 acquire 会在上一对
  // 显示完之前挡住（FIFO 节拍），不会死锁。
  img_count = std::max(img_count, 8u);
  if (caps.maxImageCount > 0) img_count = std::min(img_count, caps.maxImageCount);
  // 固定 8 张（OPT_PACING：4/5/6/8 实测无差别，交换链张数不再可调）。
  Logf("[vk] swapchain 图片数=%u (min=%u max=%u)", img_count, caps.minImageCount,
       caps.maxImageCount);

  VkSwapchainCreateInfoKHR ci{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
  ci.surface = surface_;
  ci.minImageCount = img_count;
  ci.imageFormat = chosen.format;
  ci.imageColorSpace = chosen.colorSpace;
  ci.imageExtent = extent_;
  ci.imageArrayLayers = 1;
  ci.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
  // [present-queue] 渲染在 graphics family、present 在另一 family → 必须 CONCURRENT 共享
  // （EXCLUSIVE 下 present 队列的 family 必须拥有 swapchain image，需逐张 ownership 转移）。
  uint32_t share_fams[2] = {queue_family_, present_queue_on_ ? present_family_ : queue_family_};
  if (present_queue_on_) {
    ci.imageSharingMode = VK_SHARING_MODE_CONCURRENT;
    ci.queueFamilyIndexCount = 2;
    ci.pQueueFamilyIndices = share_fams;
  } else {
    ci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
  }
  ci.preTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
  ci.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
  // 呈现模式：默认尝试 MAILBOX（present 不阻塞主循环）；不支持时退回 FIFO。
  // FIFO 下 present 会卡到垂直同步：一次呈现 2 帧就要 16.7ms，
  // 主循环的其他工作（采集/等待）一超时就丢一个 vsync，输出掉到 80 帧。
  VkPresentModeKHR present_mode = VK_PRESENT_MODE_FIFO_KHR;
  {
    uint32_t pm_count = 0;
    vkGetPhysicalDeviceSurfacePresentModesKHR(physical_device_, surface_, &pm_count, nullptr);
    std::vector<VkPresentModeKHR> pms(pm_count);
    if (pm_count > 0) {
      vkGetPhysicalDeviceSurfacePresentModesKHR(physical_device_, surface_, &pm_count, pms.data());
    }
    bool has_mailbox = false, has_immediate = false;
    for (auto m : pms) {
      if (m == VK_PRESENT_MODE_MAILBOX_KHR) has_mailbox = true;
      if (m == VK_PRESENT_MODE_IMMEDIATE_KHR) has_immediate = true;
    }
    {
      char modes[128] = {};
      for (auto m : pms) {
        const char* n = m == VK_PRESENT_MODE_IMMEDIATE_KHR   ? "IMMEDIATE"
                        : m == VK_PRESENT_MODE_MAILBOX_KHR   ? "MAILBOX"
                        : m == VK_PRESENT_MODE_FIFO_KHR      ? "FIFO"
                        : m == VK_PRESENT_MODE_FIFO_RELAXED_KHR ? "FIFO_RELAXED"
                                                             : "?";
        if (strlen(modes) + strlen(n) + 2 < sizeof(modes)) {
          if (modes[0]) strcat(modes, ",");
          strcat(modes, n);
        }
      }
      Logf("[vk] 支持的 present modes: %s", modes);
    }
    if (present_mode_ == 2 && has_mailbox) present_mode = VK_PRESENT_MODE_MAILBOX_KHR;
    else if (present_mode_ == 1 && has_immediate) present_mode = VK_PRESENT_MODE_IMMEDIATE_KHR;
    Logf("[vk] present mode = %s (mailbox 支持=%d, immediate 支持=%d)",
         present_mode == VK_PRESENT_MODE_MAILBOX_KHR ? "MAILBOX"
         : present_mode == VK_PRESENT_MODE_IMMEDIATE_KHR ? "IMMEDIATE" : "FIFO",
         has_mailbox ? 1 : 0, has_immediate ? 1 : 0);
  }
  ci.presentMode = present_mode;
  ci.clipped = VK_TRUE;
  ci.oldSwapchain = swapchain_;

  VK_CHECK(vkCreateSwapchainKHR(device_, &ci, nullptr, &swapchain_));

  uint32_t n = 0;
  vkGetSwapchainImagesKHR(device_, swapchain_, &n, nullptr);
  swap_images_.resize(n);
  vkGetSwapchainImagesKHR(device_, swapchain_, &n, swap_images_.data());

  swap_views_.resize(n);
  for (uint32_t i = 0; i < n; ++i) {
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = swap_images_[i];
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = swap_format_;
    vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VK_CHECK(vkCreateImageView(device_, &vi, nullptr, &swap_views_[i]));
  }
  Logf("[vk] swapchain %ux%u, %u 张, format=%d", extent_.width, extent_.height, n,
       static_cast<int>(swap_format_));
  return true;
}

// ---------------------------------------------------------------- images

bool Renderer::CreateImportTarget() {
  VkExternalMemoryImageCreateInfo ext{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO};
  ext.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_BIT;

  if (!pfn_get_handle_props_) {
    Logf("[vk] 取不到 vkGetMemoryWin32HandlePropertiesKHR，无法导入 D3D11 纹理");
    return false;
  }

  for (uint32_t s = 0; s < (uint32_t)capture_count_; ++s) {
    VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ci.pNext = &ext;
    ci.imageType = VK_IMAGE_TYPE_2D;
    ci.format = VK_FORMAT_B8G8R8A8_UNORM;
    ci.extent = {width_, height_, 1};
    ci.mipLevels = 1;
    ci.arrayLayers = 1;
    ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkResult create_r = vkCreateImage(device_, &ci, nullptr, &capture_image_[s]);
    if (create_r != VK_SUCCESS) {
      Logf("[vk] vkCreateImage(OPTIMAL) -> %d，尝试 LINEAR", (int)create_r);
      ci.tiling = VK_IMAGE_TILING_LINEAR;
      create_r = vkCreateImage(device_, &ci, nullptr, &capture_image_[s]);
    }
    if (create_r != VK_SUCCESS) {
      Logf("[vk] 导入纹理失败: %d (%ux%u)", (int)create_r, width_, height_);
      return false;
    }

    VkMemoryRequirements req{};
    vkGetImageMemoryRequirements(device_, capture_image_[s], &req);

    VkMemoryWin32HandlePropertiesKHR hp{VK_STRUCTURE_TYPE_MEMORY_WIN32_HANDLE_PROPERTIES_KHR};
    VK_CHECK(pfn_get_handle_props_(
        device_, VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_BIT, cfg_handles_[s], &hp));

    VkImportMemoryWin32HandleInfoKHR imp{VK_STRUCTURE_TYPE_IMPORT_MEMORY_WIN32_HANDLE_INFO_KHR};
    imp.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_BIT;
    imp.handle = cfg_handles_[s];
    imp.name = nullptr;

    VkMemoryDedicatedAllocateInfo ded{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
    ded.pNext = &imp;
    ded.image = capture_image_[s];

    const uint32_t type_bits = req.memoryTypeBits & hp.memoryTypeBits;
    const uint32_t idx = FindHostVisibleMemory(type_bits, 0);
    if (idx == UINT32_MAX) {
      Logf("[vk] 找不到可导入的显存类型 (req=0x%X, acc=0x%X)", req.memoryTypeBits,
           hp.memoryTypeBits);
      return false;
    }

    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.pNext = &ded;
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = idx;
    VK_CHECK(vkAllocateMemory(device_, &ai, nullptr, &capture_memory_[s]));
    VK_CHECK(vkBindImageMemory(device_, capture_image_[s], capture_memory_[s], 0));

    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = capture_image_[s];
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = VK_FORMAT_B8G8R8A8_UNORM;
    vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VK_CHECK(vkCreateImageView(device_, &vi, nullptr, &capture_view_[s]));
  }

  VkSamplerCreateInfo si{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
  si.magFilter = VK_FILTER_LINEAR;
  si.minFilter = VK_FILTER_LINEAR;
  si.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
  si.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
  si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
  si.maxLod = 1.0f;
  VK_CHECK(vkCreateSampler(device_, &si, nullptr, &sampler_));

  Logf("[vk] 已导入抓屏纹理 x%d %ux%u", capture_count_, width_, height_);
  return true;
}

bool Renderer::CreateWorkingImages(const RendererConfig& cfg) {
  const uint32_t hw = (width_ + kFlowDiv - 1) / kFlowDiv;
  const uint32_t hh = (height_ + kFlowDiv - 1) / kFlowDiv;

  auto make = [&](VkFormat fmt, uint32_t w, uint32_t h, VkImageUsageFlags usage, VkImage* img,
                  VkDeviceMemory* mem, VkImageView* view) -> bool {
    VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ci.imageType = VK_IMAGE_TYPE_2D;
    ci.format = fmt;
    ci.extent = {w, h, 1};
    ci.mipLevels = 1;
    ci.arrayLayers = 1;
    ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = usage;
    ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (vkCreateImage(device_, &ci, nullptr, img) != VK_SUCCESS) return false;

    VkMemoryRequirements req{};
    vkGetImageMemoryRequirements(device_, *img, &req);
    const uint32_t idx = FindHostVisibleMemory(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (idx == UINT32_MAX) return false;

    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = idx;
    if (vkAllocateMemory(device_, &ai, nullptr, mem) != VK_SUCCESS) return false;
    if (vkBindImageMemory(device_, *img, *mem, 0) != VK_SUCCESS) return false;

    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = *img;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = fmt;
    vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    return vkCreateImageView(device_, &vi, nullptr, view) == VK_SUCCESS;
  };

  for (uint32_t s = 0; s < kSlots; ++s) {
    // [batch-a-2] prev_image_ 不再预分配（原 10×~8MB≈83MB 常驻；XMX_PREV_DIRECT 默认开时
    // RecordPrevCopy 短路、从不使用）。拷贝路径首次用时 EnsurePrevImage 按槽懒建。
    // RGBA16F：xy = 光流(x,y)，zw = 自身(未平滑)光流(x,y) —— XMX 用空余行算出来，供合成端做一致性门控
    if (!make(VK_FORMAT_R16G16B16A16_SFLOAT, hw, hh,
              VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
              &flow_image_[s], &flow_memory_[s], &flow_view_[s])) return false;
    if (!make(VK_FORMAT_R16G16B16A16_SFLOAT, hw, hh,
              VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
              &flow_ref_image_[s], &flow_ref_memory_[s], &flow_ref_view_[s])) return false;
  }

  VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
  bci.size = 8 * 16 * sizeof(float);
  bci.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
  VK_CHECK(vkCreateBuffer(device_, &bci, nullptr, &weights_buffer_));
  VkMemoryRequirements breq{};
  vkGetBufferMemoryRequirements(device_, weights_buffer_, &breq);
  const uint32_t bidx = FindHostVisibleMemory(
      breq.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
  VkMemoryAllocateInfo bai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
  bai.allocationSize = breq.size;
  bai.memoryTypeIndex = bidx;
  VK_CHECK(vkAllocateMemory(device_, &bai, nullptr, &weights_memory_));
  VK_CHECK(vkBindBufferMemory(device_, weights_buffer_, weights_memory_, 0));

  void* mapped = nullptr;
  VK_CHECK(vkMapMemory(device_, weights_memory_, 0, VK_WHOLE_SIZE, 0, &mapped));
  float* w = static_cast<float*>(mapped);
  std::memset(w, 0, 8 * 16 * sizeof(float));
  // 行 0 = vx、行 1 = vy；k = tap*2 + 通道（tap 0..7 是 3x3 去掉右下角 -> 含中心 tap 4）
  // 之前把 16 个 k 全都给了权重：跨通道串扰（vx 混进 vy）+ 均匀场下流值缩到 0.63 倍并旋转，
  // 运动时就是一块一块的错位小方块。改成：自身 0.5 + 同通道 8 邻域平均 0.5（均匀场保持 1.0）。
  for (int tap = 0; tap < 8; ++tap) {
    w[0 * 16 + tap * 2 + 0] = 0.5f / 8.0f;  // vx 行只看 vx 通道
    w[1 * 16 + tap * 2 + 1] = 0.5f / 8.0f;  // vy 行只看 vy 通道
  }
  w[0 * 16 + 4 * 2 + 0] += 0.5f;  // 自身 50%
  w[1 * 16 + 4 * 2 + 1] += 0.5f;
  // XMX 的 8 行只用了 0/1 行（平滑后 vx/vy），其余 6 行空转；
  // 行 2/3 输出「自身光流」（恒等），合成端用它和行 0/1 的差判断这块光流是否可信。
  w[2 * 16 + 4 * 2 + 0] = 1.0f;
  w[3 * 16 + 4 * 2 + 1] = 1.0f;
  vkUnmapMemory(device_, weights_memory_);

  // ---------------- IFRNet 资源（权重 + 每槽张量池/aux/输出图） ----------------
  {
    VkPhysicalDeviceMemoryProperties mp{};
    vkGetPhysicalDeviceMemoryProperties(physical_device_, &mp);
    char mbuf[640];
    int mo = snprintf(mbuf, sizeof(mbuf), "[vk] memory types:");
    for (uint32_t i = 0; i < mp.memoryTypeCount && mo < (int)sizeof(mbuf) - 48; ++i) {
      mo += snprintf(mbuf + mo, sizeof(mbuf) - mo, " %u:0x%x", i,
                     (unsigned)mp.memoryTypes[i].propertyFlags);
    }
    Logf("%s", mbuf);
  }
  // 顺序：先试 NPU（npu=1 时优先）。NPU 成功时**不创建** GPU ifnet 回退资源
  // （权重 9.5MB / 张量池 36.9MB / split-K 26.2MB / 5 条管线，约 76MB）；只有 NPU 不可用
  // （npu=0、初始化失败、桥接 buffer 失败）才按需创建 GPU ifnet。
  // ifnet_active_ = 本帧走哪条 IFRNet 路径；ifnet_gpu_ = GPU ifnet 资源已创建；ifnet_npu_ = NPU 可用。
  ifnet_active_ = false;
  ifnet_gpu_ = false;
  ifnet_npu_ = false;
  ifnet_rife_ = false;
  ifnet_rife_npu_ = false;

  // 按需创建 GPU ifnet 回退（权重；后续张量池/split-K/5 条管线由 ifnet_gpu_ 把关）。幂等。
  auto initGpuIfnet = [&]() {
    if (ifnet_gpu_ || !cfg.enable_ifnet || !xmx_active_) return;
    if (!xmx_f16_acc_) {
      Logf("[ifnet] 设备没有 f16 累加器 cooperative matrix 形状，GPU ifnet 不可用");
      return;
    }
    wchar_t dir[MAX_PATH]{};
    GetModuleFileNameW(nullptr, dir, MAX_PATH);
    wchar_t* slash = wcsrchr(dir, L'\\');
    if (slash) *slash = 0;
    wchar_t wpath[MAX_PATH]{};
    swprintf_s(wpath, L"%s\\weights\\ifrnet_f16.bin", dir);

    HANDLE fh = CreateFileW(wpath, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                            FILE_ATTRIBUTE_NORMAL, nullptr);
    if (fh == INVALID_HANDLE_VALUE) {
      Logf("[ifnet] 权重文件不存在（%ls），走块匹配路径", wpath);
      return;
    }
    const size_t want = size_t(kIfrWeightCount) * 2;
    LARGE_INTEGER sz{};
    GetFileSizeEx(fh, &sz);
    if (sz.QuadPart < (LONGLONG)want) {
      Logf("[ifnet] 权重文件不完整（%lld / %zu 字节），走块匹配路径",
           (long long)sz.QuadPart, want);
      CloseHandle(fh);
      return;
    }
    // 权重 buffer：HOST_VISIBLE 常驻映射，一次性灌入
    VkBufferCreateInfo wb{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    wb.size = want;
    wb.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    VkResult r = vkCreateBuffer(device_, &wb, nullptr, &ifnet_weights_buf_);
    if (r == VK_SUCCESS) {
      VkMemoryRequirements req{};
      vkGetBufferMemoryRequirements(device_, ifnet_weights_buf_, &req);
      VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
      ai.allocationSize = req.size;
      ai.memoryTypeIndex = FindHostVisibleMemory(
          req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
      if (ai.memoryTypeIndex != UINT32_MAX &&
          vkAllocateMemory(device_, &ai, nullptr, &ifnet_weights_mem_) == VK_SUCCESS &&
          vkBindBufferMemory(device_, ifnet_weights_buf_, ifnet_weights_mem_, 0) == VK_SUCCESS) {
        void* mapped = nullptr;
        if (vkMapMemory(device_, ifnet_weights_mem_, 0, VK_WHOLE_SIZE, 0, &mapped) == VK_SUCCESS) {
          DWORD read_bytes = 0;
          if (ReadFile(fh, mapped, (DWORD)want, &read_bytes, nullptr) && read_bytes == want) {
            ifnet_weights_mapped_ = mapped;
            ifnet_gpu_ = true;
            Logf("[ifnet] 权重加载成功：%zu KB，%zu 层（学习型插帧）", want / 1024,
                 sizeof(kIfrLayers) / sizeof(kIfrLayers[0]));
          } else {
            Logf("[ifnet] 权重读取失败，走块匹配路径");
            vkUnmapMemory(device_, ifnet_weights_mem_);
          }
        }
      }
    }
    if (!ifnet_gpu_) {
      if (ifnet_weights_buf_) {
        vkDestroyBuffer(device_, ifnet_weights_buf_, nullptr);
        ifnet_weights_buf_ = VK_NULL_HANDLE;
      }
      if (ifnet_weights_mem_) {
        vkFreeMemory(device_, ifnet_weights_mem_, nullptr);
        ifnet_weights_mem_ = VK_NULL_HANDLE;
      }
    }
    CloseHandle(fh);
  };

  // ---- Intel NPU（OpenVINO C API）：npu=1 且 ifnet=1 时优先；失败则回退 GPU ifnet / 块匹配 ----
  // 流图/掩码图网格：NPU 成功时 = 档位网格（XMX_NPU_TIER）；GPU ifnet 回退仍 = 112×64。
  flow_nw_ = kIfrNW;
  flow_nh_ = kIfrNH;
  bool npu_init_failed = false;
  if (cfg.enable_ifnet && cfg.enable_npu) {
    wchar_t dir[MAX_PATH]{};
    GetModuleFileNameW(nullptr, dir, MAX_PATH);
    wchar_t* slash = wcsrchr(dir, L'\\');
    if (slash) *slash = 0;
    wchar_t wov[MAX_PATH]{};
    swprintf_s(wov, L"%s\\openvino", dir);

    auto file_exists_w = [](const wchar_t* p) {
      const DWORD a = GetFileAttributesW(p);
      return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
    };
    auto tier_path = [&](const NpuFlowTier& t, wchar_t* dst, size_t cap) {
      swprintf_s(dst, cap, L"%s\\%s", dir, t.rel_model);
    };

    // ---- [rife-gpu]/[rife-npu] 独立后端开关：XMX_FG_BACKEND=rife_gpu|rife_npu|ifnet_npu（默认）----
    //   rife_gpu：OpenVINO 5.1 GPU f16 跑 288×160 RIFE flow+mask（weights\gpu\..._288x160.xml）；
    //   rife_npu：OpenVINO 5.1 NPU f16 + NPU_TURBO=YES + ol2 latency 跑 128×256 RIFE flow+mask
    //             （weights\gpu\..._128x256.xml，H=128 W=256；rife-npu-int8 报告 3.43 ms / 30.23 dB）；
    //   成功后仍置 ifnet_npu_=true：复用同一条 NPU 异步流水线（npuin/npuout 桥、
    //   depth 3 pending 对、延迟 present），只是 CPU「infer」引擎换成 RifeGpu。
    //   网格走 flow_nw_/flow_nh_：npuin 下采样(uv=(p+.5)/nw,nh)、npuout 的 sx=src_w/NW sy=src_h/NH、
    //   interp rife 分支按全屏 uv 双线性采样 flow/mask → 128×256 不需要改 shader 常数。
    // [v11.0] 默认后端 = rife_npu（RIFE flow-only 128×256 NPU f16+TURBO）；
    //   XMX_FG_BACKEND=ifnet_npu|npu → 旧 IFRNet NPU 路径；rife_gpu → 288×160 GPU 实验档。
    bool want_rife = true;
    bool want_rife_npu = true;
    if (const char* be = std::getenv("XMX_FG_BACKEND"); be && *be) {
      want_rife = false;
      want_rife_npu = false;
      char bel[32] = {};
      snprintf(bel, sizeof(bel), "%s", be);
      for (char* p = bel; *p; ++p) *p = static_cast<char>(std::tolower(static_cast<unsigned char>(*p)));
      if (std::strcmp(bel, "rife_gpu") == 0) {
        want_rife = true;
      } else if (std::strcmp(bel, "rife_npu") == 0) {
        want_rife = true;
        want_rife_npu = true;
      } else if (std::strcmp(bel, "ifnet_npu") != 0 && std::strcmp(bel, "npu") != 0) {
        Logf("[backend] 未知 XMX_FG_BACKEND=\"%s\"（支持 ifnet_npu|rife_gpu|rife_npu）→ 按默认 rife_npu", bel);
        want_rife = true;
        want_rife_npu = true;
      }
    }
    Logf("[backend] XMX_FG_BACKEND=%s%s",
         want_rife ? (want_rife_npu ? "rife_npu" : "rife_gpu") : "ifnet_npu",
         want_rife ? (want_rife_npu ? "（RIFE flow+mask，NPU f16+NPU_TURBO 128×256）"
                                    : "（RIFE flow+mask，GPU f16 288×160）")
                   : "（默认：RIFE-NPU）");
    if (want_rife) {
      const char* rtag = want_rife_npu ? "rife-npu" : "rife-gpu";
      // [v11.8] rife_npu 默认 flow 网格 160×288（flowgrid-exp: +2.18 dB，NPU 1.37×，14/14 胜）；
      //   可用 XMX_RIFE_GRID=HxW 改（128x256/160x288/192x320/96x160 模型都在 weights\gpu\）。
      int rw = want_rife_npu ? 288 : 288;
      int rh = want_rife_npu ? 160 : 160;
      wchar_t wrif[MAX_PATH]{};
      // [flowgrid-exp] rife_npu 的 flow 网格可由 XMX_RIFE_GRID=HxW 指定（如 160x288）；
      // 模型文件名沿用 NPU 档的 HxW 约定：weights\gpu\rife415_lite_flowonly_<H>x<W>.xml。
      // 未设置/无效 → 原默认 128×256。只影响 rife_npu（rife_gpu 仍是 288×160 GPU 档）。
      int g_h = 0, g_w = 0;
      const char* ge = std::getenv("XMX_RIFE_GRID");
      if (want_rife_npu && ge && *ge && sscanf_s(ge, "%dx%d", &g_h, &g_w) == 2 && g_h > 0 && g_w > 0) {
        rw = g_w;
        rh = g_h;
        swprintf_s(wrif, MAX_PATH, L"%s\\weights\\gpu\\rife415_lite_flowonly_%dx%d.xml", dir, rh, rw);
        Logf("[rife-npu] XMX_RIFE_GRID=%s → 网格 W=%d H=%d，模型 %ls", ge, rw, rh, wrif);
      } else {
        if (want_rife_npu && ge && *ge)
          Logf("[rife-npu] XMX_RIFE_GRID=\"%s\" 无效（要 HxW，如 160x288）→ 用默认 160x288", ge);
        swprintf_s(wrif, MAX_PATH, L"%s\\weights\\gpu\\%s", dir,
                   want_rife_npu ? L"rife415_lite_flowonly_160x288.xml"
                                 : L"rife415_lite_flowonly_288x160.xml");
      }
      Logf("[%s] 模型 %ls", rtag, wrif);
      const double tr0 = NowSeconds();
      if (rife_gpu_impl_.Init(wrif, wov, rw, rh, want_rife_npu ? "NPU" : "GPU")) {
        ifnet_rife_ = true;
        ifnet_rife_npu_ = want_rife_npu;
        ifnet_npu_ = true;  // 走 NPU 异步流水线（同一套桥/排队），引擎是 RifeGpu
        flow_nw_ = (uint32_t)rw;
        flow_nh_ = (uint32_t)rh;
        npu_flow_w_ = (uint32_t)rw;
        npu_flow_h_ = (uint32_t)rh;
        Logf("[%s] RIFE flow 网格 = %dx%d（XMX_FG_BACKEND=%s, %s OV 5.1）", rtag, rw, rh,
             want_rife_npu ? "rife_npu" : "rife_gpu",
             want_rife_npu ? "NPU f16+NPU_TURBO+ol2_latency" : "GPU f16");
        Logf("[%s] RIFE init 总耗时 %.2f s（compile+预热，一次性）", rtag, NowSeconds() - tr0);
      } else {
        Logf("[%s] RIFE %s Init 失败 → 回退默认 NPU IFRNet 路径", rtag,
             want_rife_npu ? "NPU" : "GPU");
      }
    }

    if (!ifnet_npu_) {
    // ---- 档位：XMX_NPU_TIER=112x64|176x96|224x128（默认 224x128）----
    char want[32] = {};
    if (const char* te = std::getenv("XMX_NPU_TIER"); te && *te) {
      snprintf(want, sizeof(want), "%s", te);
    } else {
      snprintf(want, sizeof(want), "%s", kDefaultNpuFlowTier);
    }
    for (char* p = want; *p; ++p) *p = static_cast<char>(std::tolower(static_cast<unsigned char>(*p)));
    const NpuFlowTier* tier = nullptr;
    for (const auto& t : kNpuFlowTiers) {
      if (std::strcmp(t.name, want) == 0) tier = &t;
    }
    if (!tier) {
      Logf("[ifnet-npu] 未知/不支持 XMX_NPU_TIER=\"%s\"（支持 112x64|176x96|224x128；"
           "168x96 因 in 168x96→out 176x96 网格不一致不支持）→ 回退 112x64", want);
      tier = &kNpuFlowTiers[0];
    }

    // 模型路径：XMX_NPU_MODEL（可选，绝对路径或相对 exe 目录）优先；否则按档位选。
    // 注意：XMX_NPU_MODEL 只换文件路径，网格仍由 XMX_NPU_TIER 决定，两者必须匹配。
    wchar_t wmodel[MAX_PATH]{};
    bool have_model = false;
    if (const char* me = std::getenv("XMX_NPU_MODEL"); me && *me) {
      wchar_t mp[MAX_PATH]{};
      if (MultiByteToWideChar(CP_UTF8, 0, me, -1, mp, MAX_PATH) > 0) {
        const bool abs = (mp[0] == L'\\' && mp[1] == L'\\') || (mp[0] && mp[1] == L':');
        if (abs) wcscpy_s(wmodel, mp);
        else swprintf_s(wmodel, L"%s\\%s", dir, mp);
        have_model = file_exists_w(wmodel);
        if (have_model) Logf("[ifnet-npu] XMX_NPU_MODEL 覆盖模型: %ls", wmodel);
        else Logf("[ifnet-npu] XMX_NPU_MODEL 不存在: %ls → 按 tier 默认模型", wmodel);
      }
    }
    if (!have_model) {
      tier_path(*tier, wmodel, MAX_PATH);
      have_model = file_exists_w(wmodel);
    }
    if (!have_model) {
      Logf("[ifnet-npu] tier=%s 的模型缺失: %ls → 回退 112x64", tier->name, wmodel);
      tier = &kNpuFlowTiers[0];
      tier_path(*tier, wmodel, MAX_PATH);
      have_model = file_exists_w(wmodel);
      if (!have_model) {  // 兼容旧安装（只有 ifrnet_nowarp_out4.*）
        swprintf_s(wmodel, L"%s\\weights\\npu\\ifrnet_nowarp_out4.xml", dir);
        have_model = file_exists_w(wmodel);
        if (have_model) Logf("[ifnet-npu] 112x64 改用旧模型: %ls", wmodel);
      }
      if (!have_model)
        Logf("[ifnet-npu] 112x64 模型也缺失: %ls（NPU Init 将失败→GPU/块匹配回退）", wmodel);
    }
    npu_flow_w_ = tier->w;
    npu_flow_h_ = tier->h;
    Logf("[ifnet-npu] tier=%s → 网格 %ux%u，模型 %ls", tier->name, npu_flow_w_, npu_flow_h_, wmodel);

    const double tn0 = NowSeconds();
    if (ifnet_npu_impl_.Init(wmodel, wov, (int)npu_flow_w_, (int)npu_flow_h_)) {
      ifnet_npu_ = true;
      flow_nw_ = npu_flow_w_;
      flow_nh_ = npu_flow_h_;
      Logf("[ifnet-npu] NPU 流网格 = %ux%u (tier=%s)", flow_nw_, flow_nh_, tier->name);
      Logf("[ifnet-npu] NPU init 总耗时 %.2f s（compile+预热，一次性）", NowSeconds() - tn0);
    } else {
      npu_init_failed = true;
      // 非 112 档 Init 失败（模型/形状/驱动）→ 再试 112x64，保证不会比旧版更差。
      if (tier != &kNpuFlowTiers[0]) {
        wchar_t w112[MAX_PATH]{};
        tier_path(kNpuFlowTiers[0], w112, MAX_PATH);
        bool ok112 = file_exists_w(w112);
        if (!ok112) {
          swprintf_s(w112, L"%s\\weights\\npu\\ifrnet_nowarp_out4.xml", dir);
          ok112 = file_exists_w(w112);
        }
        if (ok112) {
          Logf("[ifnet-npu] tier=%s Init 失败 → 回退 112x64 重试", tier->name);
          npu_flow_w_ = kNpuFlowTiers[0].w;
          npu_flow_h_ = kNpuFlowTiers[0].h;
          const double tn1 = NowSeconds();
          if (ifnet_npu_impl_.Init(w112, wov, (int)npu_flow_w_, (int)npu_flow_h_)) {
            ifnet_npu_ = true;
            flow_nw_ = npu_flow_w_;
            flow_nh_ = npu_flow_h_;
            tier = &kNpuFlowTiers[0];
            Logf("[ifnet-npu] NPU 流网格 = %ux%u (tier=%s)", flow_nw_, flow_nh_, tier->name);
            Logf("[ifnet-npu] NPU init 总耗时 %.2f s（含 112 回退重试）", NowSeconds() - tn0);
          } else {
            Logf("[ifnet-npu] 112x64 重试也失败（%.2f s）", NowSeconds() - tn1);
          }
        }
      }
      if (!ifnet_npu_) {
        flow_nw_ = kIfrNW;
        flow_nh_ = kIfrNH;
      }
    }
    }  // if (!ifnet_npu_)（未走 rife_gpu 或 rife 失败 → 默认 NPU IFRNet 路径）
  }
  if (ifnet_npu_) {
    ifnet_active_ = true;
    if (ifnet_rife_)
      Logf("%s RIFE flow+mask 走 %s 推理（复用 NPU 异步流水线：npuin→RifeGpu→npuout→interp rife 分支）",
           ifnet_rife_npu_ ? "[rife-npu]" : "[rife-gpu]", ifnet_rife_npu_ ? "NPU" : "GPU");
    else
      Logf("[ifnet-npu] IFRNet 走 NPU 推理（GPU ifnet 回退资源未预建，NPU 不可用时按需创建）");
  } else {
    initGpuIfnet();
    ifnet_active_ = ifnet_gpu_;
    if (npu_init_failed)
      Logf("[ifnet-npu] NPU 不可用 → 回退 %s", ifnet_gpu_ ? "GPU ifnet" : "块匹配路径");
    if (cfg.enable_ifnet && cfg.enable_npu && !ifnet_active_)
      Logf("[ifnet-npu] NPU 与 GPU ifnet 都不可用，走块匹配路径");
  }

  auto mkbuf = [&](VkDeviceSize size, VkBufferUsageFlags usage, VkMemoryPropertyFlags props,
                   VkBuffer* buf, VkDeviceMemory* mem) {
    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.size = size;
    bi.usage = usage;
    if (vkCreateBuffer(device_, &bi, nullptr, buf) != VK_SUCCESS) return false;
    VkMemoryRequirements req{};
    vkGetBufferMemoryRequirements(device_, *buf, &req);
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = FindHostVisibleMemory(req.memoryTypeBits, props);
    if (ai.memoryTypeIndex == UINT32_MAX ||
        vkAllocateMemory(device_, &ai, nullptr, mem) != VK_SUCCESS ||
        vkBindBufferMemory(device_, *buf, *mem, 0) != VK_SUCCESS) {
      if (*mem) {
        vkFreeMemory(device_, *mem, nullptr);
        *mem = VK_NULL_HANDLE;
      }
      vkDestroyBuffer(device_, *buf, nullptr);
      *buf = VK_NULL_HANDLE;
      return false;
    }
    return true;
  };
  // aux 缓冲：interp.frag 的 binding 7 静态引用，任何模式下都必须绑有效 buffer；
  // vkCmdFillBuffer 清零需要 TRANSFER_DST。
  for (uint32_t s = 0; s < kSlots; ++s) {
    if (!mkbuf(12 * 4,
               VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
               VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
               &ifnet_aux_buf_[s], &ifnet_aux_mem_[s])) {
      Logf("[ifnet] aux 缓冲分配失败");
      return false;
    }
  }

  // NPU 桥接 buffer：每槽 2×[3,NH,NW] f32 in + out4(8×NH×NW f32) out，HOST_VISIBLE|HOST_COHERENT 常驻映射。
  // （分配/映射失败 → 放弃 NPU，回退 GPU ifnet / 块匹配）
  if (ifnet_active_ && ifnet_npu_) {
    bool ok = true;
    const size_t npu_plane = size_t(flow_nw_) * size_t(flow_nh_);
    const size_t npu_in_floats = 3 * npu_plane;  // 每张图；buffer = 2×
    // [rife-gpu]/[rife-npu] RIFE 输入 = [1,7,H,W]（rife_gpu 160×288；rife_npu 128×256）：
    // img0 3 平面 + img1 3 平面 + t 平面（预热时填 0.5）；默认 IFRNet NPU 仍是 2×[3,H,W] = 6 平面。
    const size_t npu_in_total = ifnet_rife_ ? size_t(7) * npu_plane : size_t(2) * npu_in_floats;
    const size_t npu_out_floats = 8 * npu_plane;
    // 优先 HOST_CACHED 的 host-visible coherent 类型（本机 type3=0xf）：CPU 读 npuin 的 in-buf
    // 时 WC/非缓存内存只有 ~150MB/s（172KB 要 1.1ms）；cached 类型 memcpy 只要 ~0.02ms。
    const VkMemoryPropertyFlags npu_props =
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT |
        VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
    const VkMemoryPropertyFlags npu_fallback =
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    auto mknpu = [&](VkDeviceSize bytes, VkBuffer* buf, VkDeviceMemory* mem) -> bool {
      if (!mkbuf(bytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, npu_props, buf, mem)) {
        if (!mkbuf(bytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, npu_fallback, buf, mem)) return false;
      }
      return true;
    };
    for (uint32_t s = 0; s < kSlots && ok; ++s) {
      if (!mknpu(VkDeviceSize(npu_in_total) * sizeof(float),
                 &ifnet_npu_in_buf_[s], &ifnet_npu_in_mem_[s])) { ok = false; break; }
      if (!mknpu(VkDeviceSize(npu_out_floats) * sizeof(float),
                 &ifnet_npu_out_buf_[s], &ifnet_npu_out_mem_[s])) { ok = false; break; }
      void* mp = nullptr;
      if (vkMapMemory(device_, ifnet_npu_in_mem_[s], 0, VK_WHOLE_SIZE, 0, &mp) != VK_SUCCESS) { ok = false; break; }
      ifnet_npu_in_map_[s] = mp;
      mp = nullptr;
      if (vkMapMemory(device_, ifnet_npu_out_mem_[s], 0, VK_WHOLE_SIZE, 0, &mp) != VK_SUCCESS) { ok = false; break; }
      ifnet_npu_out_map_[s] = mp;
      if (ifnet_rife_) {
        // t 平面常量 0.5（npuin 只写 6 个图像平面，永不覆盖这一平面）；out4 后 3 个 res 平面恒 0。
        float* inm = static_cast<float*>(ifnet_npu_in_map_[s]);
        std::fill(inm + 6 * npu_plane, inm + 7 * npu_plane, 0.5f);
        std::memset(ifnet_npu_out_map_[s], 0, npu_out_floats * sizeof(float));
      }
    }
    if (!ok) {
      for (uint32_t s = 0; s < kSlots; ++s) {
        if (ifnet_npu_in_map_[s]) { vkUnmapMemory(device_, ifnet_npu_in_mem_[s]); ifnet_npu_in_map_[s] = nullptr; }
        if (ifnet_npu_out_map_[s]) { vkUnmapMemory(device_, ifnet_npu_out_mem_[s]); ifnet_npu_out_map_[s] = nullptr; }
        if (ifnet_npu_in_buf_[s]) { vkDestroyBuffer(device_, ifnet_npu_in_buf_[s], nullptr); ifnet_npu_in_buf_[s] = VK_NULL_HANDLE; }
        if (ifnet_npu_in_mem_[s]) { vkFreeMemory(device_, ifnet_npu_in_mem_[s], nullptr); ifnet_npu_in_mem_[s] = VK_NULL_HANDLE; }
        if (ifnet_npu_out_buf_[s]) { vkDestroyBuffer(device_, ifnet_npu_out_buf_[s], nullptr); ifnet_npu_out_buf_[s] = VK_NULL_HANDLE; }
        if (ifnet_npu_out_mem_[s]) { vkFreeMemory(device_, ifnet_npu_out_mem_[s], nullptr); ifnet_npu_out_mem_[s] = VK_NULL_HANDLE; }
      }
      ifnet_npu_impl_.Shutdown();
      rife_gpu_impl_.Shutdown();
      ifnet_rife_ = false;
      ifnet_rife_npu_ = false;
      ifnet_npu_ = false;
      flow_nw_ = kIfrNW;
      flow_nh_ = kIfrNH;
      initGpuIfnet();  // NPU 桥建立失败 → 现在按需创建 GPU ifnet 回退
      ifnet_active_ = ifnet_gpu_;
      Logf("[ifnet-npu] 桥接 buffer 分配/映射失败 → 回退 %s", ifnet_gpu_ ? "GPU ifnet" : "块匹配路径");
    } else {
      Logf("[ifnet-npu] 桥接 buffer x %u 槽: in %.1f KB + out %.1f KB / 槽（host-visible coherent 常驻映射）",
           kSlots, double(npu_in_total) * 4 / 1024.0,
           double(npu_out_floats) * 4 / 1024.0);
    }
  }

  if (ifnet_active_) {
    const auto& T = ifr_tensors();
    auto mkimg = [&](VkImage* img, VkDeviceMemory* mem, VkImageView* view) {
      VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
      ii.imageType = VK_IMAGE_TYPE_2D;
      ii.format = VK_FORMAT_R16G16B16A16_SFLOAT;
      ii.extent = {flow_nw_, flow_nh_, 1};
      ii.mipLevels = 1;
      ii.arrayLayers = 1;
      ii.samples = VK_SAMPLE_COUNT_1_BIT;
      ii.tiling = VK_IMAGE_TILING_OPTIMAL;
      ii.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
      ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
      if (vkCreateImage(device_, &ii, nullptr, img) != VK_SUCCESS) return false;
      VkMemoryRequirements req{};
      vkGetImageMemoryRequirements(device_, *img, &req);
      VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
      ai.allocationSize = req.size;
      ai.memoryTypeIndex = FindHostVisibleMemory(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
      if (ai.memoryTypeIndex == UINT32_MAX) ai.memoryTypeIndex = FindHostVisibleMemory(req.memoryTypeBits, 0);
      if (vkAllocateMemory(device_, &ai, nullptr, mem) != VK_SUCCESS ||
          vkBindImageMemory(device_, *img, *mem, 0) != VK_SUCCESS)
        return false;
      VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
      vi.image = *img;
      vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
      vi.format = VK_FORMAT_R16G16B16A16_SFLOAT;
      vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
      return vkCreateImageView(device_, &vi, nullptr, view) == VK_SUCCESS;
    };
    bool ok = true;
    for (uint32_t s = 0; s < kSlots && ok; ++s) {
      // 张量池：device-local 优先（无需 CPU 写）
      if (ifnet_gpu_ && !mkbuf(VkDeviceSize(T.total) * 2,
                 VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                 VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
                 &ifnet_tensor_buf_[s], &ifnet_tensor_mem_[s])) {
        if (ifnet_gpu_ && !mkbuf(VkDeviceSize(T.total) * 2,
                   VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, 0,
                   &ifnet_tensor_buf_[s], &ifnet_tensor_mem_[s]))
          ok = false;
      }
      // split-K f32 部分和 scratch（device-local 优先；仅 split 路径读写）
      if (ifnet_gpu_ && ok && !mkbuf(VkDeviceSize(kSplitKMaxFloats) * sizeof(float),
                       VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                       VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
                       &ifnet_split_buf_[s], &ifnet_split_mem_[s])) {
        if (ifnet_gpu_ && !mkbuf(VkDeviceSize(kSplitKMaxFloats) * sizeof(float),
                   VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, 0,
                   &ifnet_split_buf_[s], &ifnet_split_mem_[s]))
          ok = false;
      }
      if (ok && !mkimg(&ifnet_flow_image_[s], &ifnet_flow_memory_[s], &ifnet_flow_view_[s]))
        ok = false;
      if (ok && !mkimg(&ifnet_mask_image_[s], &ifnet_mask_memory_[s], &ifnet_mask_view_[s]))
        ok = false;
    }
    if (!ok) {
      Logf("[ifnet] 输出图/张量池分配失败，回退块匹配路径");
      ifnet_active_ = false;
      ifnet_gpu_ = false;
      if (ifnet_npu_) {
        ifnet_npu_impl_.Shutdown();
        rife_gpu_impl_.Shutdown();
        ifnet_rife_ = false;
        ifnet_rife_npu_ = false;
        ifnet_npu_ = false;
      }
      flow_nw_ = kIfrNW;
      flow_nh_ = kIfrNH;
    } else {
      if (ifnet_gpu_) {
        Logf("[ifnet] 张量池 %u f16 x %u 槽 = %.1f MB", T.total, kSlots,
             double(T.total) * 2 * kSlots / 1048576.0);
        Logf("[ifnet] split-K partial %.2f MB x %u 槽（%u f32 / 槽）",
             double(kSplitKMaxFloats) * 4 / 1048576.0, kSlots, kSplitKMaxFloats);
      }
      if (ifnet_npu_) Logf("[ifnet-npu] 流图/掩码图就绪: %u 槽 RGBA16F %ux%u", kSlots, flow_nw_, flow_nh_);
    }
  }
  return true;
}

// ---------------------------------------------------------------- descriptors / pipelines

bool Renderer::CreateDescriptors() {
  // binding 9 已删除（12 个 shader 均未引用它）；10/11/12 保持原编号，描述符编号允许不连续。
  VkDescriptorSetLayoutBinding b[12]{};
  for (int i = 0; i < 3; ++i) {
    b[i].binding = static_cast<uint32_t>(i);
    b[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    b[i].descriptorCount = 1;
    b[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
  }
  for (int i = 3; i < 5; ++i) {
    b[i].binding = static_cast<uint32_t>(i);
    b[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    b[i].descriptorCount = 1;
    b[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
  }
  b[5].binding = 5;
  b[5].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  b[5].descriptorCount = 1;
  b[5].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
  // ifnet：张量池 / aux（含 mean，interp 也要读）/ mask 图采样
  b[6].binding = 6;
  b[6].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  b[6].descriptorCount = 1;
  b[6].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
  b[7].binding = 7;
  b[7].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  b[7].descriptorCount = 1;
  b[7].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
  b[8].binding = 8;
  b[8].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
  b[8].descriptorCount = 1;
  b[8].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
  // binding 10：split-K f32 部分和 scratch（ifnet_conv 写、ifnet_splitk_reduce 读）
  b[9].binding = 10;
  b[9].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  b[9].descriptorCount = 1;
  b[9].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
  // binding 11 / 12：NPU 桥接 buffer（npuin 写 in-buf；npuout 读 out4）
  b[10].binding = 11;
  b[10].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  b[10].descriptorCount = 1;
  b[10].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
  b[11].binding = 12;
  b[11].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  b[11].descriptorCount = 1;
  b[11].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;

  VkDescriptorSetLayoutCreateInfo lci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
  lci.bindingCount = 12;
  lci.pBindings = b;
  VK_CHECK(vkCreateDescriptorSetLayout(device_, &lci, nullptr, &set_layout_));

  VkDescriptorPoolSize sizes[] = {
      {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 4 * kSlots},
      {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 2 * kSlots},
      {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 6 * kSlots},
  };
  VkDescriptorPoolCreateInfo pci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
  pci.maxSets = kSlots;
  pci.poolSizeCount = 3;
  pci.pPoolSizes = sizes;
  VK_CHECK(vkCreateDescriptorPool(device_, &pci, nullptr, &desc_pool_));

  std::vector<VkDescriptorSetLayout> layouts(kSlots, set_layout_);
  VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
  ai.descriptorPool = desc_pool_;
  ai.descriptorSetCount = kSlots;
  ai.pSetLayouts = layouts.data();
  VK_CHECK(vkAllocateDescriptorSets(device_, &ai, desc_set_.data()));

  // w[] 下标 → 实际 binding 号（9 已删，10/11/12 保持原编号）
  static constexpr uint32_t kWriteBinding[12] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 10, 11, 12};
  for (uint32_t s = 0; s < kSlots; ++s) {
    const uint32_t prev_slot = (s + kSlots - 1) % kSlots;
    // binding 2/3/4：ifnet 时绑 ifnet 输出图；否则绑块匹配的流图
    VkImageView view2, view3, view4, view8;
    if (ifnet_active_) {
      view2 = ifnet_flow_view_[s];   // interp 读流
      view3 = ifnet_flow_view_[s];   // ifnet_out 写流
      view4 = ifnet_mask_view_[s];   // ifnet_out 写 mask
      view8 = ifnet_mask_view_[s];   // interp 读 mask
    } else {
      view2 = xmx_active_ ? flow_ref_view_[s] : flow_view_[s];
      view3 = flow_view_[s];
      view4 = flow_ref_view_[s];
      view8 = flow_view_[s];         // 占位（不读）
    }
    VkDescriptorImageInfo ii0{sampler_, prev_view_[prev_slot], VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo ii1{sampler_, capture_view_[s < (uint32_t)capture_count_ ? s : 0], VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo ii2{sampler_, view2, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo si0{VK_NULL_HANDLE, view3, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo si1{VK_NULL_HANDLE, view4, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo ii8{sampler_, view8, VK_IMAGE_LAYOUT_GENERAL};
    // 权重：GPU ifnet 时是全网络权重，否则是 refine 的占位核
    VkDescriptorBufferInfo bw{ifnet_gpu_ ? ifnet_weights_buf_ : weights_buffer_, 0, VK_WHOLE_SIZE};
    // binding 6/7 被 interp.frag / ifnet shader 静态引用，必须绑有效 buffer（不能是空句柄）
    VkDescriptorBufferInfo bt{ifnet_gpu_ ? ifnet_tensor_buf_[s] : weights_buffer_, 0, VK_WHOLE_SIZE};
    VkDescriptorBufferInfo ba{ifnet_aux_buf_[s], 0, VK_WHOLE_SIZE};
    VkDescriptorBufferInfo bs{ifnet_gpu_ ? ifnet_split_buf_[s] : weights_buffer_, 0, VK_WHOLE_SIZE};
    // NPU 桥接 buffer：NPU 未启用时绑 weights_buffer_ 占位（shader 不读）
    VkDescriptorBufferInfo bni{ifnet_npu_ ? ifnet_npu_in_buf_[s] : weights_buffer_, 0, VK_WHOLE_SIZE};
    VkDescriptorBufferInfo bno{ifnet_npu_ ? ifnet_npu_out_buf_[s] : weights_buffer_, 0, VK_WHOLE_SIZE};

    VkWriteDescriptorSet w[12]{};
    for (int i = 0; i < 12; ++i) {
      w[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
      w[i].dstSet = desc_set_[s];
      w[i].dstBinding = kWriteBinding[i];
      w[i].descriptorCount = 1;
    }
    w[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; w[0].pImageInfo = &ii0;
    w[1].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; w[1].pImageInfo = &ii1;
    w[2].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; w[2].pImageInfo = &ii2;
    w[3].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;           w[3].pImageInfo = &si0;
    w[4].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;           w[4].pImageInfo = &si1;
    w[5].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;          w[5].pBufferInfo = &bw;
    w[6].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;          w[6].pBufferInfo = &bt;
    w[7].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;          w[7].pBufferInfo = &ba;
    w[8].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; w[8].pImageInfo = &ii8;
    w[9].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;         w[9].pBufferInfo = &bs;   // binding 10
    w[10].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;        w[10].pBufferInfo = &bni;  // binding 11
    w[11].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;        w[11].pBufferInfo = &bno;  // binding 12
    vkUpdateDescriptorSets(device_, 12, w, 0, nullptr);
  }
  return true;
}

bool Renderer::CreatePipelines() {
  // 所有管线共用同一个布局：最大 push constant 块是 IfrConvPC = 7*ivec4 = 112 字节，
  // 因此 range 必须覆盖 112B（规范保证 maxPushConstantsSize >= 128）。
  VkPushConstantRange pcr{VK_SHADER_STAGE_COMPUTE_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 128};
  VkPipelineLayoutCreateInfo plci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
  plci.setLayoutCount = 1;
  plci.pSetLayouts = &set_layout_;
  plci.pushConstantRangeCount = 1;
  plci.pPushConstantRanges = &pcr;
  VK_CHECK(vkCreatePipelineLayout(device_, &plci, nullptr, &pipe_layout_));

  // --- flow.comp ---
  {
    VkShaderModule m = MakeModule(shaders::flow, shaders::flow_size);
    if (!m) return false;
    VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    ci.stage.module = m;
    ci.stage.pName = "main";
    ci.layout = pipe_layout_;
    VK_CHECK(vkCreateComputePipelines(device_, VK_NULL_HANDLE, 1, &ci, nullptr, &flow_pipeline_));
    vkDestroyShaderModule(device_, m, nullptr);
  }

  // --- flow_match.comp（可选）：XMX int8 块匹配 ---
  if (xmx_active_) {
    VkShaderModule m = MakeModule(shaders::flow_match, shaders::flow_match_size);
    if (m) {
      VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
      ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
      ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
      ci.stage.module = m;
      ci.stage.pName = "main";
      ci.layout = pipe_layout_;
      VkResult mr = vkCreateComputePipelines(device_, VK_NULL_HANDLE, 1, &ci, nullptr,
                                             &flow_match_pipeline_);
      if (mr != VK_SUCCESS) {
        Logf("[vk] flow_match 管线创建失败: %d", (int)mr);
        flow_match_pipeline_ = VK_NULL_HANDLE;
      }
      vkDestroyShaderModule(device_, m, nullptr);
    }
  }

  // --- refine_xmx.comp（可选） ---
  if (xmx_active_) {
    VkShaderModule m = MakeModule(shaders::refine_xmx, shaders::refine_xmx_size);
    if (!m) return false;
    VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    ci.stage.module = m;
    ci.stage.pName = "main";
    ci.layout = pipe_layout_;
    VK_CHECK(vkCreateComputePipelines(device_, VK_NULL_HANDLE, 1, &ci, nullptr, &refine_pipeline_));
    vkDestroyShaderModule(device_, m, nullptr);
  }

  // --- ifnet 系列（GPU/XMX 全网络 或 NPU 桥；npu=1 时优先 NPU） ---
  if (ifnet_active_) {
    auto mkcomp = [this](const uint8_t* code, size_t size, VkPipeline* pipe) {
      VkShaderModule m = MakeModule(code, size);
      if (!m) return false;
      VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
      ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
      ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
      ci.stage.module = m;
      ci.stage.pName = "main";
      ci.layout = pipe_layout_;
      VkResult r = vkCreateComputePipelines(device_, VK_NULL_HANDLE, 1, &ci, nullptr, pipe);
      vkDestroyShaderModule(device_, m, nullptr);
      return r == VK_SUCCESS;
    };
    if (ifnet_gpu_) {
      if (!mkcomp(shaders::ifnet_conv, shaders::ifnet_conv_size, &ifnet_conv_pipeline_)) return false;
      if (!mkcomp(shaders::ifnet_splitk_reduce, shaders::ifnet_splitk_reduce_size,
                  &ifnet_split_pipeline_)) return false;
      if (!mkcomp(shaders::ifnet_prep, shaders::ifnet_prep_size, &ifnet_prep_pipeline_)) return false;
      if (!mkcomp(shaders::ifnet_warp, shaders::ifnet_warp_size, &ifnet_warp_pipeline_)) return false;
      if (!mkcomp(shaders::ifnet_out, shaders::ifnet_out_size, &ifnet_out_pipeline_)) return false;
      Logf("[ifnet] 5 条 GPU ifnet 管线创建完成");
    }
    if (ifnet_npu_) {
      if (!mkcomp(shaders::ifnet_npuin, shaders::ifnet_npuin_size, &ifnet_npuin_pipeline_)) return false;
      if (!mkcomp(shaders::ifnet_npuout, shaders::ifnet_npuout_size, &ifnet_npuout_pipeline_)) return false;
      Logf("[ifnet-npu] npuin/npuout 2 条桥接管线创建完成");
    }
  }

  // --- interp.vert / interp.frag ---
  {
    VkAttachmentDescription att{};
    att.format = swap_format_;
    att.samples = VK_SAMPLE_COUNT_1_BIT;
    att.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    att.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    att.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    att.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    att.finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;

    VkAttachmentReference ref{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkSubpassDescription sub{};
    sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    sub.colorAttachmentCount = 1;
    sub.pColorAttachments = &ref;

    VkSubpassDependency dep{};
    dep.srcSubpass = VK_SUBPASS_EXTERNAL;
    dep.dstSubpass = 0;
    dep.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
    dep.dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dep.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    dep.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;

    VkRenderPassCreateInfo rpci{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
    rpci.attachmentCount = 1;
    rpci.pAttachments = &att;
    rpci.subpassCount = 1;
    rpci.pSubpasses = &sub;
    rpci.dependencyCount = 1;
    rpci.pDependencies = &dep;
    VK_CHECK(vkCreateRenderPass(device_, &rpci, nullptr, &render_pass_));

    VkShaderModule vs = MakeModule(shaders::interp_vert, shaders::interp_vert_size);
    VkShaderModule fs = MakeModule(shaders::interp_frag, shaders::interp_frag_size);
    if (!vs || !fs) return false;

    VkPipelineShaderStageCreateInfo stages[2]{};
    stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = vs;
    stages[0].pName = "main";
    stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].module = fs;
    stages[1].pName = "main";

    VkPipelineVertexInputStateCreateInfo vin{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    vp.viewportCount = 1;
    vp.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.cullMode = VK_CULL_MODE_NONE;
    rs.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    rs.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineColorBlendAttachmentState cba{};
    cba.colorWriteMask = 0xF;
    VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    cb.attachmentCount = 1;
    cb.pAttachments = &cba;

    VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    ds.dynamicStateCount = 2;
    ds.pDynamicStates = dyn;

    VkGraphicsPipelineCreateInfo gci{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    gci.stageCount = 2;
    gci.pStages = stages;
    gci.pVertexInputState = &vin;
    gci.pInputAssemblyState = &ia;
    gci.pViewportState = &vp;
    gci.pRasterizationState = &rs;
    gci.pMultisampleState = &ms;
    gci.pColorBlendState = &cb;
    gci.pDynamicState = &ds;
    gci.layout = pipe_layout_;
    gci.renderPass = render_pass_;
    VK_CHECK(vkCreateGraphicsPipelines(device_, VK_NULL_HANDLE, 1, &gci, nullptr, &interp_pipeline_));

    vkDestroyShaderModule(device_, vs, nullptr);
    vkDestroyShaderModule(device_, fs, nullptr);

    framebuffers_.resize(swap_views_.size());
    for (size_t i = 0; i < swap_views_.size(); ++i) {
      VkFramebufferCreateInfo fci{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
      fci.renderPass = render_pass_;
      fci.attachmentCount = 1;
      fci.pAttachments = &swap_views_[i];
      fci.width = extent_.width;
      fci.height = extent_.height;
      fci.layers = 1;
      VK_CHECK(vkCreateFramebuffer(device_, &fci, nullptr, &framebuffers_[i]));
    }
  }
  return true;
}

bool Renderer::CreateCommandObjects() {
  VkCommandPoolCreateInfo ci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
  ci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
  ci.queueFamilyIndex = queue_family_;
  VK_CHECK(vkCreateCommandPool(device_, &ci, nullptr, &cmd_pool_));

  VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
  ai.commandPool = cmd_pool_;
  ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
  ai.commandBufferCount = 2 * kSlots;  // 前半 compute，后半 present
  std::array<VkCommandBuffer, 2 * kSlots> all{};
  VK_CHECK(vkAllocateCommandBuffers(device_, &ai, all.data()));
  for (uint32_t s = 0; s < kSlots; ++s) {
    cmd_[s] = all[s];
    cmd_present_[s] = all[kSlots + s];
  }

  VkCommandBuffer c0 = cmd_[0];
  VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  vkBeginCommandBuffer(c0, &bi);
  // 导入的采集图只创建了 capture_count_ 张；工作图（prev/flow/flow_ref/ifnet）是
  // kSlots 套，必须全部转到 GENERAL（WGC 零拷贝时 capture_count_ 可能小于 kSlots）。
  for (uint32_t s = 0; s < (uint32_t)capture_count_; ++s) {
    TransitionImage(c0, capture_image_[s], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, 0,
                    VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT,
                    VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
  }
  for (uint32_t s = 0; s < kSlots; ++s) {
    for (VkImage img : {prev_image_[s], flow_image_[s], flow_ref_image_[s]}) {
      if (!img) continue;  // [batch-a-2] prev_image_ 懒分配：此时多为 NULL
      TransitionImage(c0, img, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, 0,
                      VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
                      VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
    }
    if (ifnet_active_) {
      for (VkImage img : {ifnet_flow_image_[s], ifnet_mask_image_[s]}) {
        TransitionImage(c0, img, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, 0,
                        VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
                        VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
      }
    }
  }
  vkEndCommandBuffer(c0);

  VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
  si.commandBufferCount = 1;
  si.pCommandBuffers = &c0;
  {
    std::lock_guard<std::mutex> qlk(queue_mu_);  // worker 还没启动；仍按统一规则持锁
    VK_CHECK(vkQueueSubmit(queue_, 1, &si, VK_NULL_HANDLE));
    VK_CHECK(vkQueueWaitIdle(queue_));
  }
  return true;
}

bool Renderer::CreateSyncObjects() {
  VkSemaphoreCreateInfo sci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
  VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
  fci.flags = VK_FENCE_CREATE_SIGNALED_BIT;
  VkQueryPoolCreateInfo qp{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
  qp.queryType = VK_QUERY_TYPE_TIMESTAMP;
  qp.queryCount = kQueryCount;
  for (uint32_t s = 0; s < kSlots; ++s) {
    for (uint32_t i = 0; i < kMaxPresentFrames; ++i) {
      VK_CHECK(vkCreateSemaphore(device_, &sci, nullptr, &sem_acquire_[s][i]));
      VK_CHECK(vkCreateSemaphore(device_, &sci, nullptr, &sem_render_[s][i]));
    }
    VK_CHECK(vkCreateFence(device_, &fci, nullptr, &fence_[s]));
    // present fence 初始不置位：提交前保证处于 reset 状态
    VkFenceCreateInfo pfci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VK_CHECK(vkCreateFence(device_, &pfci, nullptr, &present_fence_[s]));
    VK_CHECK(vkCreateSemaphore(device_, &sci, nullptr, &sem_compute_done_[s]));
    VK_CHECK(vkCreateQueryPool(device_, &qp, nullptr, &query_pool_[s]));
  }
  return true;
}

// ---------------------------------------------------------------- init

bool Renderer::Init(const RendererConfig& cfg) {
  // [resize] Init 可重入（Shutdown→Init 复用同一个 Renderer 实例重建）：先清掉上一代遗留的
  // 跨帧/待回收状态。尤其 present_pending_/fence_pending_ 残留 true 时，新建的
  // present_fence_/fence_ 从未 signal → main 的 TryRetirePresent 自旋 / vkWaitForFences 死等；
  // have_prev_ 残留 true → 用新分配、未初始化的 prev_image_ 插值（花屏）。
  ResetRuntimeState();
  cfg_handles_ = cfg.capture_handles;
  hwnd_ = cfg.hwnd;
  width_ = cfg.width;
  height_ = cfg.height;
  luid_ = cfg.adapter_luid;
  present_mode_ = cfg.present_mode;
  // [present-worker] vkQueuePresentKHR 线程（默认开）。XMX_PRESENT_WORKER=0 回旧的主线程
  // 直接 present 路径（A/B 对照用）。每次 Init 重读，环境变量不变时各次重建一致。
  present_worker_on_ = EnvFlag("XMX_PRESENT_WORKER", true);
  // [present-queue] 独立 present 队列（默认开；XMX_PRESENT_QUEUE=0 回旧单队列）。
  present_queue_on_ = false;
  present_family_ = UINT32_MAX;
  synth_t_base_ = cfg.synth_t;
  capture_count_ = cfg.capture_count > 0 ? std::min(cfg.capture_count, (int)kSlots) : (int)kSlots;
  for (uint32_t i = 0; i < kSlots; ++i) slot_tex_[i] = i < (uint32_t)capture_count_ ? i : 0;
  capture_lag_ = cfg.capture_lag;

  if (!CreateInstance()) return false;
  if (!PickPhysicalDevice()) return false;

  {
    VkPhysicalDeviceProperties dp{};
    vkGetPhysicalDeviceProperties(physical_device_, &dp);
    ts_period_ms_ = dp.limits.timestampPeriod / 1000000.0f;  // ns -> ms
    Logf("[vk] 时间戳周期 = %.4f ms/tick", ts_period_ms_);
  }

  // 选队列族：graphics + compute
  uint32_t qn = 0;
  vkGetPhysicalDeviceQueueFamilyProperties(physical_device_, &qn, nullptr);
  std::vector<VkQueueFamilyProperties> qs(qn);
  vkGetPhysicalDeviceQueueFamilyProperties(physical_device_, &qn, qs.data());
  queue_family_ = UINT32_MAX;
  for (uint32_t i = 0; i < qn; ++i) {
    if (qs[i].queueFlags & VK_QUEUE_GRAPHICS_BIT && qs[i].queueFlags & VK_QUEUE_COMPUTE_BIT) {
      queue_family_ = i;
      break;
    }
  }
  if (queue_family_ == UINT32_MAX) {
    Logf("[vk] 没有 graphics+compute 队列族");
    return false;
  }

  // [present-queue] 打印 queue family 全貌，并选一条支持 present 的非 graphics family 给 worker。
  //   本机（Intel Arc 140V, 101.9261）：family0 graphics+compute queueCount=1 present=yes；
  //   family1 compute-only queueCount=4 present=yes → 可取 family1 queue0 做独立 present 队列。
  //   XMX_PRESENT_QUEUE=0 / worker 关 → 不建第二条（旧行为）。
  const bool want_present_queue = EnvFlag("XMX_PRESENT_QUEUE", true) && present_worker_on_;
  if (want_present_queue) CreateSurface();  // 失败也继续：下面没有 surface 会自然回退
  for (uint32_t i = 0; i < qn; ++i) {
    VkBool32 sup = VK_FALSE;
    if (surface_) vkGetPhysicalDeviceSurfaceSupportKHR(physical_device_, i, surface_, &sup);
    Logf("[present-queue] family %u: flags=0x%X queueCount=%u present=%s%s", i, qs[i].queueFlags,
         qs[i].queueCount, !surface_ ? "?" : sup ? "yes" : "no",
         i == queue_family_ ? " (selected graphics+compute)" : "");
  }
  if (want_present_queue && surface_) {
    uint32_t cand = UINT32_MAX;
    for (uint32_t i = 0; i < qn; ++i) {
      if (i == queue_family_ || qs[i].queueCount == 0) continue;
      VkBool32 sup = VK_FALSE;
      vkGetPhysicalDeviceSurfaceSupportKHR(physical_device_, i, surface_, &sup);
      if (!sup) continue;
      // 优先 compute（能与 compute 管线/semaphore 打交道），否则任意支持 present 的 family。
      if (cand == UINT32_MAX ||
          ((qs[i].queueFlags & VK_QUEUE_COMPUTE_BIT) && !(qs[cand].queueFlags & VK_QUEUE_COMPUTE_BIT)))
        cand = i;
    }
    if (cand != UINT32_MAX) {
      present_family_ = cand;
      present_queue_on_ = true;
      Logf("[present-queue] 选中 family %u queue0 做独立 present 队列（queueCount=%u flags=0x%X）",
           cand, qs[cand].queueCount, qs[cand].queueFlags);
    } else {
      Logf("[present-queue] 没有第二个支持 present 的 family → 回退旧单队列");
    }
  } else if (want_present_queue) {
    Logf("[present-queue] CreateSurface 失败 → 回退旧单队列");
  } else if (!present_worker_on_) {
    Logf("[present-queue] worker 关闭 → 不开第二队列（单线程无争用，旧路径）");
  } else {
    Logf("[present-queue] XMX_PRESENT_QUEUE=0 → 旧单队列路径");
  }

  xmx_active_ = cfg.enable_xmx && CheckXmxSupport();
  Logf("[vk] XMX 路径: %s", xmx_active_ ? "开启（cooperative matrix）" : "关闭（回退到普通光流）");

  if (!CreateDevice()) return false;
  // 顺序有依赖：先建图（导入的采集纹理 + 工作图），再建命令缓冲里做初始布局转换
  if (!CreateImportTarget()) return false;
  if (!CreateSwapchain()) return false;
  if (!CreateWorkingImages(cfg)) return false;
  if (!CreateCommandObjects()) return false;
  if (!CreateDescriptors()) return false;
  if (!CreatePipelines()) return false;
  if (!CreateSyncObjects()) return false;

  // NPU 异步流水线深度：在途 pending 槽不能撞上"采集槽 c = r + lag"（要求 depth <= 10 - lag），
  // 也不能触发 main 的 rel_n>=4 强制回收（要求 depth <= 4）。
  // 2026-12-18 两次 A/B 结论（互相打架，按场景取）：
  //   轻载（GPU 有余量）：depth2 out 110 / bad 0/22 / [lat] 45  > depth3 99 / bad 4/29 / 55
  //   重载（GPU 饱和 98%）：depth3 out 中位 95 / min 73 / bad 1/23  >> depth2 中位 ~80 / 45–110 抖
  //                                                >>> depth4 中位 60 / bad 12/14
  // → 取 **3**（重载是当前主诉；轻载 99–110 也可接受）。depth=3=2 对在途（流水线重叠 GPU 排队延迟）。
  // 调参：XMX_NPU_DEPTH=2..4（默认 3）。NPU 只走异步流水线（同步 MVP 已删除）。
  {
    const int lag = std::clamp(capture_lag_, 1, 8);
    const int max_d = std::max(2, 10 - lag);
    // 2026-12-19 13:05（ZZZ 轻载 A/B，316 窗）：depth 2 → [lat] med 55.7→39.3ms（−16.4），
    //   out 117、bad<80 0；重载（SB GPU 98%）时 depth3 更稳（旧数据）→ 重载可 XMX_NPU_DEPTH=3。
    int d = std::clamp(std::min(2, 10 - lag), 2, 4);
    // [vela-latency] 允许显式 XMX_NPU_DEPTH=1：每对 Start 后立即 Finish（age≈0，最低延迟档）。
    // 默认 d 仍从 2 起；未设该 env 时行为不变。depth=1 时 NPU 流水线不重叠，仅作低延迟可选档。
    if (const int v = EnvInt("XMX_NPU_DEPTH", 0); v >= 1 && v <= 4) d = std::min(v, max_d);
    npu_async_depth_ = d;
    // 延迟 present 的默认：worker 关闭时沿用旧规则（FIFO=1，把 present 阻塞藏进下一对
    // infer 窗口；非 FIFO=0）。worker 开启后主循环不再被 present 阻塞，defer 只剩「晚一对
    // 显示」的纯延迟代价（~17–21ms）→ 默认关。XMX_NPU_DEFER_PRESENT=1/0 仍可双向覆盖。
    npu_defer_present_ = EnvFlag("XMX_NPU_DEFER_PRESENT",
                                 present_mode_ == 0 && !present_worker_on_);
    Logf("[present-worker] %s（XMX_PRESENT_WORKER=1 默认；0=主线程直接 present 旧路径）",
         present_worker_on_ ? "开启：present 请求入队，worker 线程 vkQueuePresentKHR"
                            : "关闭");
    if (ifnet_npu_) {
      Logf("[ifnet-npu] 异步流水线: 开启（depth=%d, lag=%d）", npu_async_depth_, capture_lag_);
      Logf("[ifnet-npu] async: defer_present=%d（默认: worker 开=0 / worker 关且 FIFO=1；XMX_NPU_DEFER_PRESENT 可覆盖）",
           npu_defer_present_ ? 1 : 0);
    }
  }

  // worker 启动放在所有同步对象/管线建好之后、ready_ 之前：任何 RenderPair 都不会看到
  // 半初始化的 worker。
  if (present_worker_on_) PresentWorkerStart();
  // [pacing2x] 2x 节拍器（只在 present worker + FIFO 下生效）：2 帧批的两张之间按
  //   src_interval_ms_/2 均匀错开（≈ pair 周期 / 2），替代「两张几乎同时入队」的 burst。
  //   XMX_PACE2X=0 回到 v11.10 行为；只节拍 count==2 的 2 帧批（3/4 帧的分数节拍批不动）。
  pace2x_on_ = EnvFlag("XMX_PACE2X", true) && present_worker_on_ && present_mode_ == 0;
  pace2x_due_ = 0.0;
  p2x_n_ = p2x_late_ = 0;
  p2x_gap_sum_ = p2x_sleep_sum_ = p2x_late_sum_ = 0.0;
  Logf("[pacing2x] %s（XMX_PACE2X=%d, FIFO=%d, worker=%d；2 帧批内按 src_interval/2 均匀错开）",
       pace2x_on_ ? "开启" : "关闭", pace2x_on_ ? 1 : 0, present_mode_ == 0 ? 1 : 0,
       present_worker_on_ ? 1 : 0);

  // 画质 A1–A3 已固化开启（A5 已删）。
  Logf("[quality] A1 ringclamp=1 A2 mask_reweight=1 A3 static_exit=1（固定开启）");

  ready_ = true;
  Logf("[vk] 初始化完成");
  return true;
}

// ---------------------------------------------------------------- frame

// 栅栏已 signal 后的统一回收：复位 + 读回 GPU 时间戳。
// 之前 TryWaitFence 只复位不读回，零拷贝路径每帧走它，导致统计系统性丢失快帧。
bool Renderer::RetireComputeFence(uint32_t slot) {
  vkResetFences(device_, 1, &fence_[slot]);
  fence_pending_[slot] = false;
  if (query_pool_[slot] != VK_NULL_HANDLE && ts_period_ms_ > 0.0f) {
    // 只读 0..3（每帧必写）；4..11 只有 ifnet 分支写，单独读，非 ifnet 模式下不可用
    uint64_t ts[12] = {};
    VkResult qr = vkGetQueryPoolResults(device_, query_pool_[slot], 0, 4, sizeof(ts), ts,
                                        sizeof(uint64_t), VK_QUERY_RESULT_64_BIT);
    if (qr == VK_SUCCESS) {
      acc_flow_ += double(ts[1] - ts[0]) * ts_period_ms_;
      acc_refine_ += double(ts[2] - ts[1]) * ts_period_ms_;
      acc_render_ += double(ts[3] - ts[2]) * ts_period_ms_;
      ++acc_frames_;
    }
    // NPU 模式只写 4/5（npuin），不写 6..11；ifnet 分阶段统计改由 [ifnet-npu] 走 CPU 计时，
    // 这里跳过 4..11 的读取（避免拿上一轮/未写 query 的旧值误累加）。
    VkResult qr2 = ifnet_npu_ ? VK_NOT_READY
                              : vkGetQueryPoolResults(device_, query_pool_[slot], 4, 8,
                                         sizeof(uint64_t) * 8, ts + 4, sizeof(uint64_t),
                                         VK_QUERY_RESULT_64_BIT);
    if (qr2 == VK_SUCCESS) {
      // ifnet 分阶段：4=start 5=prep 6=enc 7=dec4 8=dec3 9=dec2 10=dec1 11=out
      if (ts[11] > ts[4] && ts[4] > 0) {
        const double p = double(ts_period_ms_);
        static const int kSeg[7] = {5, 6, 7, 8, 9, 10, 11};
        for (int i = 0; i < 7; ++i) {
          ifnet_acc_[i] += double(ts[kSeg[i]] - ts[kSeg[i] - 1]) * p;
        }
        if (++ifnet_frames_ >= 30) {
          const double n = double(ifnet_frames_);
          Logf("[ifnet-perf] prep %.2f | enc %.2f | dec4 %.2f | dec3 %.2f | dec2 %.2f | dec1 %.2f | out %.2f ms (avg)",
               ifnet_acc_[0] / n, ifnet_acc_[1] / n, ifnet_acc_[2] / n, ifnet_acc_[3] / n,
               ifnet_acc_[4] / n, ifnet_acc_[5] / n, ifnet_acc_[6] / n);
          for (double& v : ifnet_acc_) v = 0.0;
          ifnet_frames_ = 0;
        }
      }
    }
  }
  return true;
}

bool Renderer::TryWaitFence(uint32_t slot) {
  if (slot >= kSlots || !ready_) return true;
  // NPU 异步：该槽有一个还没 finish 的 NPU 对。主循环在「拿到新帧之前」会反复对同一个 r 调
  // TryWaitFence(r)（此时 pending[r]==false，不会重入 RenderPair）——这里必须**不等**，
  // 否则会把刚提交的 CB1 立刻等掉（= 退回同步）。真正要等该槽的调用方走 WaitFence()，
  // 那里会按 FIFO 把 pending 对收尾到该槽空闲。
  // （采集槽 c 与 pending 槽不相交由 depth <= 10 - lag 保证，见 Init。）
  if (NpuSlotPending(slot)) return true;
  if (!fence_pending_[slot]) return true;
  VkResult r = vkGetFenceStatus(device_, fence_[slot]);
  if (r != VK_SUCCESS) return false;
  return RetireComputeFence(slot);
}

bool Renderer::TryRetirePresent(uint32_t slot) {
  // NPU 异步：该槽的 NPU 对还没 finish → present 还没提交 → 不能算 retired（WGC 纹理不能提前释放）。
  if (NpuSlotPending(slot)) return false;
  if (slot >= kSlots || !present_pending_[slot]) return true;
  // [present-worker] worker 还没把该槽的 present 请求全部发出去（或还在 vkQueuePresentKHR
  // 里阻塞）→ 不能 retire：sem_render_/描述符仍被 worker 的 present 使用。present fence 可能
  // 早已 signal（CB 在 present 调用之前就执行完），只查 fence 会提前复用 → 竞态。
  if (present_worker_on_ && !present_worker_done_[slot].load(std::memory_order_acquire))
    return false;
  if (vkGetFenceStatus(device_, present_fence_[slot]) != VK_SUCCESS) return false;
  vkResetFences(device_, 1, &present_fence_[slot]);
  present_pending_[slot] = false;
  return true;
}

bool Renderer::WaitFence(uint32_t slot) {
  if (slot >= kSlots || !ready_) return true;
  // 非正常路径（槽还在 NPU 异步流水线里就被复用，如 lag/槽序异常）：先把最老的 pending 对收尾，
  // 直到该槽空闲（每次 Finish 都会出队一个，必然终止）。
  while (NpuSlotPending(slot) && npu_q_n_ > 0) {
    if (!FinishOneNpuPair()) break;
  }
  if (NpuSlotPending(slot)) return false;
  if (!fence_pending_[slot]) return true;  // 该槽还没提交过，栅栏上没有在途工作
  const double tWait = NowSeconds();
  // [batch-a-4] 3s 上限：GPU hang/device lost 时返回 TIMEOUT→false（VK_CHECK），main 转重建，不再无限等
  VK_CHECK(vkWaitForFences(device_, 1, &fence_[slot], VK_TRUE, 3ull * 1000 * 1000 * 1000));
  last_wait_ms_ = static_cast<float>((NowSeconds() - tWait) * 1000.0);
  return RetireComputeFence(slot);
}

void Renderer::SetSlotTexture(uint32_t slot, uint32_t tex) {
  if (slot >= kSlots || tex >= (uint32_t)capture_count_) {
    // [pool-10-hotfix] 越界 = 采集池比渲染器导入数大（历史 bug：池 12/kSlots 10 → 静默 stale 绑定）。
    static bool warned = false;
    if (!warned) {
      warned = true;
      Logf("[vk] 警告：SetSlotTexture 越界 slot=%u tex=%u（capture_count=%d）→ 沿用旧绑定（检查 kMaxTex≤kSlots）",
           slot, tex, capture_count_);
    }
    return;
  }
  if (slot_tex_[slot] == tex) return;
  slot_tex_[slot] = tex;
  if (!device_ || !desc_set_[slot]) return;
  VkDescriptorImageInfo ii{sampler_, capture_view_[tex], VK_IMAGE_LAYOUT_GENERAL};
  VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
  w.dstSet = desc_set_[slot];
  w.dstBinding = 1;  // uCur
  w.descriptorCount = 1;
  w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
  w.pImageInfo = &ii;
  vkUpdateDescriptorSets(device_, 1, &w, 0, nullptr);
}

// [opt-gpuwork] prev 直采：uPrev（binding 0）直接绑上一对渲染帧的 WGC 池纹理，
// 配合 RecordPrevCopy 的短路：去掉每对一次全屏 prev 拷贝（8MB 读 + 8MB 写）。
// 生命周期：main 在调用前已 TryRetirePresent(slot)（本槽 present 已完成，描述符可改）；
// 该 prev 纹理由 main 的 rel 列表保活到「消费它的一对」present fence 完成才 ReleaseTexture。
void Renderer::SetSlotPrevTexture(uint32_t slot, uint32_t tex) {
  if (slot >= kSlots || tex >= (uint32_t)capture_count_) {
    static bool warned = false;  // [pool-10-hotfix] 同 SetSlotTexture
    if (!warned) {
      warned = true;
      Logf("[vk] 警告：SetSlotPrevTexture 越界 slot=%u tex=%u（capture_count=%d）→ 沿用旧绑定（检查 kMaxTex≤kSlots）",
           slot, tex, capture_count_);
    }
    return;
  }
  // 注意：不能做「slot_prev_tex_[slot]==tex 就跳过」的缓存——数组零初始化，首次传 tex=0 会被误判
  // 成「已绑过」而留下未初始化的 prev_view_ 绑定（2026-12-18 dump 验证抓到的真 bug）。
  slot_prev_tex_[slot] = tex;
  prev_direct_active_ = true;
  if (!device_ || !desc_set_[slot]) return;
  VkDescriptorImageInfo ii{sampler_, capture_view_[tex], VK_IMAGE_LAYOUT_GENERAL};
  VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
  w.dstSet = desc_set_[slot];
  w.dstBinding = 0;  // uPrev
  w.descriptorCount = 1;
  w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
  w.pImageInfo = &ii;
  vkUpdateDescriptorSets(device_, 1, &w, 0, nullptr);
}

// ---------------------------------------------------------------- ifnet 推理录制

void Renderer::RecordIfnet(VkCommandBuffer cmd, VkDescriptorSet ds, uint32_t slot, float t) {
  const auto& T = ifr_tensors();
  constexpr uint32_t kNetPix = kIfrNW * kIfrNH;  // 7168

  // SSBO 层间屏障（compute -> compute，write -> read）
  auto ssbo_barrier = [&]() {
    VkMemoryBarrier b{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    b.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &b, 0, nullptr, 0, nullptr);
  };

  struct ConvSrc { int32_t off, c0, cn, per; };
  const ConvSrc kNone{-1, 0, 0, 0};

  auto stamp = [&](int q) {
    vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, query_pool_[slot], q);
  };
  // bench 模式：每个 dispatch 之后打一个点（12 起递增），用于逐层计时
  auto mark = [&]() {
    if (bench_stamps_) {
      stamp(bench_q_);
      ++bench_q_;
    }
  };

  // conv 层录制（layerIdx 索引 kIfrLayers；输出 W×H；源最多 3 段拼接；res = ResBlock 残差）
  auto conv = [&](uint32_t layerIdx, int32_t dst, int32_t W, int32_t H, ConvSrc s0, ConvSrc s1,
                  ConvSrc s2, int32_t res_off, int32_t res_per) {
    const auto& L = kIfrLayers[layerIdx];
    const int mode = (int)L.kind;               // 0=conv 1=convs2 2=convt
    // convs2（stride-2, pad=1, kernel=3）输入尺寸恰为 2W×2H；边界检查必须覆盖最后一列/行。
    const int Win = (mode == 1) ? (2 * W) : (mode == 2 ? W / 2 : W);
    const int Hin = (mode == 1) ? (2 * H) : (mode == 2 ? H / 2 : H);
    IfrConvPC p{};
    p.a0[0] = (int32_t)L.w_off; p.a0[1] = (int32_t)L.b_off; p.a0[2] = (int32_t)L.p_off;
    p.a0[3] = dst;
    p.s0[0] = s0.off; p.s0[1] = s0.c0; p.s0[2] = s0.cn; p.s0[3] = s0.per;
    p.s1[0] = s1.off; p.s1[1] = s1.c0; p.s1[2] = s1.cn; p.s1[3] = s1.per;
    p.s2[0] = s2.off; p.s2[1] = s2.c0; p.s2[2] = s2.cn; p.s2[3] = s2.per;
    p.a1[0] = (int32_t)L.Cin; p.a1[1] = (int32_t)L.Cout; p.a1[2] = W; p.a1[3] = H;
    p.a2[0] = mode; p.a2[1] = Win; p.a2[2] = Hin; p.a2[3] = 0;
    p.a3[0] = res_off; p.a3[1] = res_per; p.a3[2] = 0; p.a3[3] = 0;
    const uint32_t tiles = (uint32_t(W) * uint32_t(H) + 7) / 8;
    const uint32_t ngrps = (L.Cout + 15) / 16;
    // split-K：K 的 segs 段均分给 S 个 split（gl_WorkGroupID.z），f32 部分和写
    // binding 10 → ifnet_splitk_reduce 求和 + bias/res/PReLU → f16。S<=1 走原路径。
    // 约束：每 split 至少 8 段（否则归约/固定开销盖过收益）、部分和 buffer 不越界。
    const int npix = W * H;
    // v3/v4 shader 的实际 K 段数：conv/convs2 = ceil(9*Cin/16)；紧凑 convt
    // （W*H%32==0 且 Cin%4==0）= Cin/4；非紧凑 convt（dec4_up）= Cin。
    const int segs = (mode == 2)
                         ? (((((W * H) & 31) == 0) && ((L.Cin & 3) == 0)) ? (int)L.Cin / 4
                                                                          : (int)L.Cin)
                         : (9 * (int)L.Cin + 15) / 16;
    int S = (layerIdx < 36) ? (int)kSplitKDefault[layerIdx] : 0;
    if (S < 2 || segs < S * 8 || !ifnet_split_pipeline_ ||
        (uint64_t)S * uint64_t(npix) * uint64_t(L.Cout) > uint64_t(kSplitKMaxFloats)) {
      S = 1;
    }
    p.a2[3] = S;
    vkCmdPushConstants(cmd, pipe_layout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(p), &p);
    if (S > 1) {
      vkCmdDispatch(cmd, tiles, ngrps, (uint32_t)S);
      ssbo_barrier();  // partial 写 → reduce 读
      // reduce：256 线程 / wg，每线程最多 4 个 f32 输出
      const uint32_t total = (uint32_t)npix * (uint32_t)L.Cout;
      const uint32_t rwg = (total + 1023u) / 1024u;
      IfrSplitPC rp{};
      rp.a0[0] = npix; rp.a0[1] = (int32_t)L.Cout; rp.a0[2] = S; rp.a0[3] = (int32_t)L.b_off;
      rp.a1[0] = (int32_t)L.p_off; rp.a1[1] = dst; rp.a1[2] = res_off; rp.a1[3] = res_per;
      vkCmdPushConstants(cmd, pipe_layout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(rp), &rp);
      vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, ifnet_split_pipeline_);
      vkCmdDispatch(cmd, rwg, 1, 1);
      ssbo_barrier();
      vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, ifnet_conv_pipeline_);
    } else {
      vkCmdDispatch(cmd, tiles, ngrps, 1);
      ssbo_barrier();
    }
    mark();
  };
  auto conv1 = [&](uint32_t layerIdx, int32_t dst, int32_t W, int32_t H, ConvSrc s0) {
    conv(layerIdx, dst, W, H, s0, kNone, kNone, -1, 0);
  };
  auto conv2 = [&](uint32_t layerIdx, int32_t dst, int32_t W, int32_t H, ConvSrc s0, ConvSrc s1) {
    conv(layerIdx, dst, W, H, s0, s1, kNone, -1, 0);
  };

  // warp/cat（mode 0/1/2）
  auto warp = [&](IfrWarpPC p) {
    vkCmdPushConstants(cmd, pipe_layout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(p), &p);
    const int n = p.a0[1] * p.a0[2];
    vkCmdDispatch(cmd, (n + 31) / 32, 1, 1);
    ssbo_barrier();
    mark();
  };

  // prep（3 个 mode）
  auto prep = [&](int mode) {
    IfrPrepPC p{};
    p.a0[0] = mode; p.a0[1] = (int32_t)kIfrNW; p.a0[2] = (int32_t)kIfrNH; p.a0[3] = (int32_t)T.img0;
    p.a1[0] = (int32_t)T.img1;
    vkCmdPushConstants(cmd, pipe_layout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(p), &p);
    vkCmdDispatch(cmd, mode == 1 ? 1 : (kNetPix + 31) / 32, 1, 1);
    ssbo_barrier();
    mark();
  };

  vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, ifnet_prep_pipeline_);
  vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe_layout_, 0, 1, &ds, 0, nullptr);
  vkCmdFillBuffer(cmd, ifnet_aux_buf_[slot], 0, 48, 0);
  {
    VkMemoryBarrier b{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         0, 1, &b, 0, nullptr, 0, nullptr);
  }
  prep(0);  // 均值 reduce
  prep(1);  // finalize
  prep(2);  // 特征物化
  stamp(5);  // prep 结束

  // ---- encoder ×2（编码器权重共享：层 0..7 同时服务 img0 / img1）----
  vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, ifnet_conv_pipeline_);
  {
    const int32_t dims[4][2] = {{56, 32}, {28, 16}, {14, 8}, {7, 4}};
    const int32_t chs[4] = {32, 48, 72, 96};
    // 特征张量按 (图, 层) 存放在固定偏移（f0_1/f0_2/... 在池里不连续），
    // 不能按 fbase + off 递增，否则会写到另一张图的槽位上。
    const int32_t feat_off[2][4] = {
        {(int32_t)T.f0_1, (int32_t)T.f0_2, (int32_t)T.f0_3, (int32_t)T.f0_4},
        {(int32_t)T.f1_1, (int32_t)T.f1_2, (int32_t)T.f1_3, (int32_t)T.f1_4}};
    for (int img = 0; img < 2; ++img) {
      ConvSrc src{(img == 0) ? (int32_t)T.img0 : (int32_t)T.img1, 0, 3, 3};
      for (int lvl = 0; lvl < 4; ++lvl) {
        const int32_t W = dims[lvl][0], H = dims[lvl][1];
        const int32_t dst = feat_off[img][lvl];
        const uint32_t layer = uint32_t(lvl * 2);   // 编码器权重共享
        // enc{N}_2 的输入是 enc{N}_1 的输出。两层若都用 dst，则第二层读写的
        // 是同一张量（3x3 邻域跨 workgroup，无全局同步 → data race）。
        // 因此 enc{N}_1 写到临时张量 enc_tmp，enc{N}_2 再从 enc_tmp 读、写回 dst。
        conv1(layer, (int32_t)T.enc_tmp, W, H, src);   // enc{N}_1（stride-2）→ 临时
        const ConvSrc now{(int32_t)T.enc_tmp, 0, chs[lvl], chs[lvl]};
        conv1(layer + 1, dst, W, H, now);              // enc{N}_2 → 特征张量
        src = ConvSrc{dst, 0, chs[lvl], chs[lvl]};
      }
    }
  }
  stamp(6);  // encoder 结束

  // ---- decoder ×4（共用模板）----
  // 参数: idx, 首层索引, 网格 W×H, C, cat 通道, ConvT 输出 CoutUp @ Wup×Hup,
  //       f0 特征偏移, f1 特征偏移, 特征通道 Cf, 上一级 ConvT 输出通道 prevUp
  auto decoder = [&](int idx, uint32_t layerIn, int32_t W, int32_t H, int32_t C, int32_t catC,
                     int32_t CoutUp, int32_t Wup, int32_t Hup, int32_t f0_off, int32_t f1_off,
                     int32_t Cf, int32_t prevUp) {
    const auto& D = T.d[idx];
    const auto& PD = T.d[idx > 0 ? idx - 1 : 0];  // idx==0 不用 PD，避免 d[-1] 越界
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, ifnet_warp_pipeline_);
    if (idx == 0) {
      // cat4 = [f0_4(96), f1_4(96), embt]
      IfrWarpPC p{};
      p.a0[0] = 0; p.a0[1] = W; p.a0[2] = H; p.a0[3] = (int32_t)D.cat;
      p.a1[0] = 0; p.a1[1] = 0; p.a1[2] = (int32_t)T.f0_4; p.a1[3] = 96;
      p.a2[0] = (int32_t)T.f1_4; p.a2[1] = 96; p.a2[2] = 0; p.a2[3] = 0;
      p.embt = t;
      warp(p);
    } else {
      // cat = [ft(上一级 out 的 [4:) 通道窗口), f0_warp, f1_warp, 流]
      // ft 来自上一级 decoder 的 ConvT 输出 out[:, 4:]：通道数 = prevUp-4，行跨度 = prevUp。
      // （之前误用本级 CoutUp，导致 dec3/2/1 的 ft 窗口/per 错误、cat 读错位。）
      const int32_t ftC = prevUp - 4;
      const int32_t ft_off = (int32_t)PD.out + 4;  // 通道窗口 [4, CoutUp)：线性偏移等价
      const int32_t flow_off = (idx == 1) ? (int32_t)PD.out : (int32_t)PD.upf;
      const int32_t flow_per = (idx == 1) ? prevUp : 4;
      IfrWarpPC p{};
      p.a0[0] = 1; p.a0[1] = W; p.a0[2] = H; p.a0[3] = (int32_t)D.cat;
      p.a1[0] = ft_off; p.a1[1] = prevUp; p.a1[2] = f0_off; p.a1[3] = Cf;
      p.a2[0] = f1_off; p.a2[1] = Cf; p.a2[2] = flow_off; p.a2[3] = flow_per;
      p.a3[0] = ftC; p.a3[1] = Cf;
      warp(p);
    }

    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, ifnet_conv_pipeline_);
    constexpr int32_t side = 32;
    conv1(layerIn, (int32_t)D.t_in, W, H, ConvSrc{(int32_t)D.cat, 0, catC, catC});
    conv1(layerIn + 1, (int32_t)D.t1, W, H, ConvSrc{(int32_t)D.t_in, 0, C, C});
    conv1(layerIn + 2, (int32_t)D.t2, W, H, ConvSrc{(int32_t)D.t1, C - side, side, C});
    conv2(layerIn + 3, (int32_t)D.t3, W, H, ConvSrc{(int32_t)D.t1, 0, C - side, C},
          ConvSrc{(int32_t)D.t2, 0, side, side});
    conv1(layerIn + 4, (int32_t)D.t4, W, H, ConvSrc{(int32_t)D.t3, C - side, side, C});
    conv(layerIn + 5, (int32_t)D.t5, W, H, ConvSrc{(int32_t)D.t3, 0, C - side, C},
         ConvSrc{(int32_t)D.t4, 0, side, side}, kNone, (int32_t)D.t_in, C);
    conv1(layerIn + 6, (int32_t)D.out, Wup, Hup, ConvSrc{(int32_t)D.t5, 0, C, C});

    if (idx == 1 || idx == 2) {
      // 流累加：upf = out[0:4] + 2*resize2x(prev_flow)
      vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, ifnet_warp_pipeline_);
      const int32_t prev_off = (idx == 1) ? (int32_t)PD.out : (int32_t)PD.upf;
      const int32_t prev_per = (idx == 1) ? prevUp : 4;
      IfrWarpPC p{};
      p.a0[0] = 2; p.a0[1] = Wup; p.a0[2] = Hup; p.a0[3] = (int32_t)D.upf;
      p.a2[2] = (int32_t)D.out; p.a2[3] = CoutUp;
      p.a3[0] = prev_off; p.a3[1] = prev_per;
      warp(p);
    }
  };

  // decoder4: 7×4, C=192, cat 193, ConvT 出 76 @ 14×8（层 8..14）
  decoder(0, 8, 7, 4, 192, 193, 76, 14, 8, 0, 0, 0, 0);
  stamp(7);
  // decoder3: 14×8, C=216, cat 220, ConvT 出 52 @ 28×16（层 15..21）
  decoder(1, 15, 14, 8, 216, 220, 52, 28, 16, (int32_t)T.f0_3, (int32_t)T.f1_3, 72, 76);
  stamp(8);
  // decoder2: 28×16, C=144, cat 148, ConvT 出 36 @ 56×32（层 22..28）
  decoder(2, 22, 28, 16, 144, 148, 36, 56, 32, (int32_t)T.f0_2, (int32_t)T.f1_2, 48, 52);
  stamp(9);
  // decoder1: 56×32, C=96, cat 100, ConvT 出 8 @ 112×64（层 29..35）
  decoder(3, 29, 56, 32, 96, 100, 8, 112, 64, (int32_t)T.f0_1, (int32_t)T.f1_1, 32, 36);
  stamp(10);

  // ---- 输出头 ----
  vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, ifnet_out_pipeline_);
  vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe_layout_, 0, 1, &ds, 0, nullptr);
  {
    IfrOutPC p{};
    p.a0[0] = (int32_t)T.d[3].out; p.a0[1] = 8; p.a0[2] = (int32_t)T.d[2].upf; p.a0[3] = 0;
    p.a1[0] = (int32_t)kIfrNW; p.a1[1] = (int32_t)kIfrNH;
    p.a1[2] = (int32_t)width_; p.a1[3] = (int32_t)height_;
    vkCmdPushConstants(cmd, pipe_layout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(p), &p);
    vkCmdDispatch(cmd, (kNetPix + 31) / 32, 1, 1);
    VkMemoryBarrier b{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    b.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 1, &b, 0, nullptr, 0, nullptr);
  }
  mark();
  stamp(11);  // ifnet 全部结束
}

// ---------------------------------------------------------------- NPU 桥（shader 侧）

// npuin：uPrev/uCur → in-buf（2×[3,NH,NW] f32 NCHW raw RGB，布局与 NPU 输入一致）。
// 提交后调用方必须等该 CB 的 fence 再让 CPU 读 in-buf（这里已加 SHADER_WRITE → HOST_READ 屏障）。
void Renderer::RecordIfnetNpuIn(VkCommandBuffer cmd, VkDescriptorSet ds, uint32_t slot) {
  (void)slot;
  vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, ifnet_npuin_pipeline_);
  vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe_layout_, 0, 1, &ds, 0, nullptr);
  const uint32_t npix = flow_nw_ * flow_nh_;
  IfrNpuInPC p{};
  p.a0[0] = (int32_t)flow_nw_;
  p.a0[1] = (int32_t)flow_nh_;
  p.a0[2] = 0;                             // img0_off
  p.a0[3] = (int32_t)(3 * npix);           // img1_off = 3*NW*NH
  vkCmdPushConstants(cmd, pipe_layout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(p), &p);
  vkCmdDispatch(cmd, (npix + 31) / 32, 1, 1);
  VkMemoryBarrier b{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
  b.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
  b.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
  vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                       0, 1, &b, 0, nullptr, 0, nullptr);
}

// npuout：out4（CPU 写好的 f32 buffer）→ ifnet_flow_image_ / ifnet_mask_image_（RGBA16F）。
// 前置 HOST_WRITE → COMPUTE_SHADER_READ 屏障；后置 COMPUTE → FRAGMENT 屏障
// （present CB 的 interp.frag 读 F/M 图，语义/屏障与 GPU ifnet_out 相同）。
void Renderer::RecordIfnetNpuOut(VkCommandBuffer cmd, VkDescriptorSet ds) {
  {
    VkMemoryBarrier hb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    hb.srcAccessMask = VK_ACCESS_HOST_WRITE_BIT;
    hb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_HOST_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         0, 1, &hb, 0, nullptr, 0, nullptr);
  }
  vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, ifnet_npuout_pipeline_);
  vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe_layout_, 0, 1, &ds, 0, nullptr);
  const int32_t plane = (int32_t)(flow_nw_ * flow_nh_);
  const uint32_t npix = (uint32_t)plane;
  IfrNpuOutPC p{};
  p.a0[0] = (int32_t)flow_nw_;
  p.a0[1] = (int32_t)flow_nh_;
  p.a0[2] = (int32_t)width_;
  p.a0[3] = (int32_t)height_;
  p.a1[0] = 0;            // flow0
  p.a1[1] = 2 * plane;    // flow1
  p.a1[2] = 4 * plane;    // mask（已 sigmoid）
  p.a1[3] = 5 * plane;    // res
  vkCmdPushConstants(cmd, pipe_layout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(p), &p);
  vkCmdDispatch(cmd, (npix + 31) / 32, 1, 1);
  VkMemoryBarrier b{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
  b.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
  b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
  vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                       VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 1, &b, 0, nullptr, 0, nullptr);
}

// ================================================================ sync / async 共用步骤
// 以下 helper 把原先 sync RenderPair 与 async NPU 路径里逐字重复的块收成一份；
// 调用顺序、信号量、屏障与原来完全一致。

// 拿 frames 张交换链图（失败打日志并返回 false）
bool Renderer::AcquireSwapImages(uint32_t slot, uint32_t frames, uint32_t* idx) {
  const double ta0 = NowSeconds();
  if (present_queue_on_) {
    // [present-queue] 独立 present 队列后 queue_mu_ 只剩主线程；但 vkAcquireNextImageKHR 与
    // worker 的 vkQueuePresentKHR 都要求 host 对 swapchain 外部同步（Vulkan 规范）→
    // swapchain_mu_ 串行。整批 frames 张尽量在一次持锁里拿完（少被 worker present 挡住）。
    // 用 timeout=0 轮询：拿不到就放锁 Sleep(1)，绝不能在持锁时阻塞等图（worker 拿不到锁 → 死锁）。
    uint32_t i = 0;
    double sw_wait_ms = 0.0;
    while (i < frames) {
      bool timed_out = false;
      {
        const double tw0 = NowSeconds();
        std::lock_guard<std::mutex> sl(swapchain_mu_);
        sw_wait_ms += (NowSeconds() - tw0) * 1000.0;
        for (; i < frames; ++i) {
          VkResult r = vkAcquireNextImageKHR(device_, swapchain_, 0, sem_acquire_[slot][i],
                                             VK_NULL_HANDLE, &idx[i]);
          if (r == VK_TIMEOUT || r == VK_NOT_READY) {
            timed_out = true;
            break;
          }
          if (r != VK_SUCCESS) {
            Logf("[vk] acquire 失败: %s", vk_result_name(r));
            return false;
          }
        }
      }
      if (i < frames && timed_out) Sleep(1);
    }
    {
      std::lock_guard<std::mutex> pl(pace_mu_);
      pace_acq_ms_.push_back((NowSeconds() - ta0) * 1000.0);
      pace_swwait_ms_.push_back(sw_wait_ms);
    }
    return true;
  }
  for (uint32_t i = 0; i < frames; ++i) {
    VkResult r;
    if (present_worker_on_) {
      // [present-worker] vkAcquireNextImageKHR 与 vkQueuePresentKHR 都要求 host 对 swapchain
      // 外部同步 → 与 worker 共用 queue_mu_。但不能持锁阻塞在 acquire 里（worker 等着锁去
      // present → 图片永远不归还 → 死锁）：用 timeout=0 轮询，每次调用期间持锁、轮询间放锁。
      for (;;) {
        {
          // 不在这里记 qwait（轮询会很多次）；整个 acquire 的墙钟已由 pace_acq_ms_/等图 统计
          std::lock_guard<std::mutex> qlk(queue_mu_);
          r = vkAcquireNextImageKHR(device_, swapchain_, 0, sem_acquire_[slot][i],
                                    VK_NULL_HANDLE, &idx[i]);
        }
        if (r != VK_TIMEOUT && r != VK_NOT_READY) break;
        Sleep(1);
      }
    } else {
      r = vkAcquireNextImageKHR(device_, swapchain_, UINT64_MAX, sem_acquire_[slot][i],
                                VK_NULL_HANDLE, &idx[i]);
    }
    if (r != VK_SUCCESS) {
      Logf("[vk] acquire 失败: %s", vk_result_name(r));
      return false;
    }
  }
  {
    std::lock_guard<std::mutex> pl(pace_mu_);
    pace_acq_ms_.push_back((NowSeconds() - ta0) * 1000.0);
  }
  return true;
}

// [pace] 包一层 vkQueuePresentKHR：记录每次 present 的提交时刻（QPC 秒）与调用阻塞时长。
//   间隔样本 = 本次 present 开始时刻 − 上次 present 开始时刻；同一对的两次 present 也各记一次
//   （burst 会表现为 <4ms 桶 + 下一对之前的 10–40ms 桶），FIFO 队列里的 wait 体现为 blk。
VkResult Renderer::QueuePresentRecorded(const VkPresentInfoKHR* pi, bool from_worker,
                                        uint64_t job_seq, uint32_t job_frame, uint32_t job_count) {
  const double t0 = NowSeconds();
  VkResult pr;
  if (present_queue_on_) {
    // [present-queue] worker 的 vkQueuePresentKHR 走独立 present 队列；只与 acquire 共用
    // swapchain_mu_（host 外部同步），不再碰 queue_mu_ → 主线程 submit 不等 worker 的 FIFO 阻塞。
    std::lock_guard<std::mutex> sl(swapchain_mu_);
    pr = vkQueuePresentKHR(present_queue_, pi);
  } else {
    std::lock_guard<std::mutex> qlk(queue_mu_);  // host 对 queue_ 的外部同步
    pr = vkQueuePresentKHR(queue_, pi);
  }
  const double t1 = NowSeconds();
  double dt_ms = 0.0;
  {
    std::lock_guard<std::mutex> pl(pace_mu_);
    if (pace_last_present_qpc_ > 0.0) {
      dt_ms = (t0 - pace_last_present_qpc_) * 1000.0;
      if (dt_ms > 0.0 && dt_ms < 60000.0) pace_intervals_ms_.push_back(dt_ms);
    }
    pace_last_present_qpc_ = t0;
    (from_worker ? pace_wblk_ms_ : pace_blk_ms_).push_back((t1 - t0) * 1000.0);
  }
  // [pacing2x] 逐帧 trace（别开：每次 present 一行+flush 会扰动）。t0=present 调用开始 QPC 秒，
  //   t1=返回；dt=与上次 t0 的差 ms；w=1 表示 worker 线程；seq/k/cnt = 入队序号 / 批内第几张 / 批大小。
  static const bool p2x_trace = EnvFlag("XMX_PACE2X_TRACE", false);
  if (p2x_trace) {
    Logf("[p2x] t0=%.6f t1=%.6f dt=%.3f blk=%.3f w=%d seq=%llu k=%u cnt=%u",
         t0, t1, dt_ms, (t1 - t0) * 1000.0, from_worker ? 1 : 0,
         static_cast<unsigned long long>(job_seq), job_frame, job_count);
  }
  return pr;
}

// [pace] 取走本 2s 窗的 present 间隔统计（取后清零；无样本返回 false）。
bool Renderer::take_present_pace(PresentPaceStats* out) {
  if (!out) return false;
  *out = PresentPaceStats{};
  std::lock_guard<std::mutex> pl(pace_mu_);
  const size_t n = pace_intervals_ms_.size();
  // [opt-pacing] acquire 耗时（等图）：无论有没有 present 间隔样本都先收走
  out->acq_n = static_cast<uint32_t>(pace_acq_ms_.size());
  if (!pace_acq_ms_.empty()) {
    double asum = 0.0, amax = 0.0;
    for (double v : pace_acq_ms_) {
      asum += v;
      if (v > amax) amax = v;
    }
    out->acq_avg_ms = asum / static_cast<double>(pace_acq_ms_.size());
    out->acq_max_ms = amax;
  }
  pace_acq_ms_.clear();
  if (n > 0) {
    double sum = 0.0;
    for (double v : pace_intervals_ms_) {
      sum += v;
      if (v < 4.0) ++out->hist[0];
      else if (v < 10.0) ++out->hist[1];
      else if (v < 20.0) ++out->hist[2];
      else if (v < 40.0) ++out->hist[3];
      else ++out->hist[4];
      if (v > 12.0) ++out->over12;
      if (v > 20.0) ++out->over20;  // [pace-smooth] 空洞占比（20-40 + >40 桶）
    }
    std::vector<double> sorted = pace_intervals_ms_;
    std::sort(sorted.begin(), sorted.end());
    out->n = static_cast<uint32_t>(n);
    out->avg_ms = sum / static_cast<double>(n);
    out->p50_ms = sorted[(n - 1) / 2];
    out->p90_ms = sorted[std::min(n - 1, static_cast<size_t>(n * 9 / 10))];
    out->max_ms = sorted.back();
  }
  out->blk_n = static_cast<uint32_t>(pace_blk_ms_.size());
  if (!pace_blk_ms_.empty()) {
    double bsum = 0.0, bmax = 0.0;
    for (double v : pace_blk_ms_) {
      bsum += v;
      if (v > bmax) bmax = v;
    }
    out->blk_avg_ms = bsum / static_cast<double>(pace_blk_ms_.size());
    out->blk_max_ms = bmax;
  }
  out->wblk_n = static_cast<uint32_t>(pace_wblk_ms_.size());
  if (!pace_wblk_ms_.empty()) {
    double bsum = 0.0, bmax = 0.0;
    for (double v : pace_wblk_ms_) {
      bsum += v;
      if (v > bmax) bmax = v;
    }
    out->wblk_avg_ms = bsum / static_cast<double>(pace_wblk_ms_.size());
    out->wblk_max_ms = bmax;
  }
  out->qwait_n = static_cast<uint32_t>(pace_qwait_ms_.size());
  if (!pace_qwait_ms_.empty()) {
    double wsum = 0.0, wmax = 0.0;
    for (double v : pace_qwait_ms_) {
      wsum += v;
      if (v > wmax) wmax = v;
    }
    out->qwait_avg_ms = wsum / static_cast<double>(pace_qwait_ms_.size());
    out->qwait_max_ms = wmax;
  }
  out->swwait_n = static_cast<uint32_t>(pace_swwait_ms_.size());
  if (!pace_swwait_ms_.empty()) {
    double wsum = 0.0, wmax = 0.0;
    for (double v : pace_swwait_ms_) {
      wsum += v;
      if (v > wmax) wmax = v;
    }
    out->swwait_avg_ms = wsum / static_cast<double>(pace_swwait_ms_.size());
    out->swwait_max_ms = wmax;
  }
  pace_intervals_ms_.clear();
  pace_blk_ms_.clear();
  pace_wblk_ms_.clear();
  pace_qwait_ms_.clear();
  pace_swwait_ms_.clear();
  // [pacing2x] 2x 节拍器窗统计
  out->p2x_n = p2x_n_;
  if (p2x_n_ > 0) {
    out->p2x_gap_ms = p2x_gap_sum_ / static_cast<double>(p2x_n_);
    out->p2x_sleep_avg_ms = p2x_sleep_sum_ / static_cast<double>(p2x_n_);
  }
  out->p2x_late = p2x_late_;
  if (p2x_late_ > 0) out->p2x_late_avg_ms = p2x_late_sum_ / static_cast<double>(p2x_late_);
  p2x_n_ = p2x_late_ = 0;
  p2x_gap_sum_ = p2x_sleep_sum_ = p2x_late_sum_ = 0.0;
  return out->acq_n > 0 || out->n > 0 || out->blk_n > 0 || out->wblk_n > 0 || out->qwait_n > 0;
}

// ================================================================ [present-worker]
// XMX_PRESENT_WORKER=1（默认）：主线程只把 present 请求（image idx + wait sem）入队，worker
// 线程做真正的 vkQueuePresentKHR。FIFO 下 vkQueuePresentKHR 可能阻塞（等 vblank/队列空位），
// 放 worker 后它只占 worker 的墙钟。Vulkan 外部同步：
//   * queue_ 的所有操作（submit/acquire/present）都持 queue_mu_（host 对 queue 串行）；
//   * vkAcquireNextImageKHR 与 vkQueuePresentKHR 都要 host 对 swapchain 串行 → 同一把 queue_mu_；
//     acquire 用 timeout=0 轮询、调用期间才持锁（不能持锁阻塞等图，否则 worker 拿不到锁去
//     present → 图永远不归还 → 死锁）；
//   * sem_render_ 只在 main 的 submit(signal)→worker 的 present(wait) 之间传递：main 在
//     post 之后不再碰它，直到 TryRetirePresent 看到 present_worker_done_ 且 present fence 完成；
//   * 重建/Shutdown 前 PresentWorkerStop() 排空队列并 join（不会对已销毁 swapchain present）。

VkResult Renderer::QueueSubmitLocked(const VkSubmitInfo* si, VkFence fence) {
  auto qlk = LockQueueTracked();
  return vkQueueSubmit(queue_, 1, si, fence);
}

// 主线程取 queue_mu_：记录等锁时间（[pace] qwait = 主循环真正被 present 串行挡住的墙钟）
std::unique_lock<std::mutex> Renderer::LockQueueTracked() {
  const double t0 = NowSeconds();
  std::unique_lock<std::mutex> lk(queue_mu_);
  const double wait_ms = (NowSeconds() - t0) * 1000.0;
  {
    std::lock_guard<std::mutex> pl(pace_mu_);
    pace_qwait_ms_.push_back(wait_ms);
  }
  return lk;
}

// present_pending_=true 的同时把 worker done 清 false：defer 时 job 会晚一对才入队，
// 期间 TryRetirePresent 不能凭（上一对的）旧 done=true 提前 retire。
void Renderer::MarkPresentPending(uint32_t slot) {
  present_pending_[slot] = true;
  if (present_worker_on_) present_worker_done_[slot].store(false, std::memory_order_release);
}

bool Renderer::EnqueuePresentJob(uint32_t slot, const uint32_t* idx, const VkSemaphore* sems,
                                 uint32_t count) {
  if (slot >= kSlots || count == 0 || count > kMaxPresentFrames) return false;
  PresentJob job;
  job.slot = slot;
  job.count = count;
  job.seq = ++present_job_seq_;
  for (uint32_t i = 0; i < count; ++i) {
    job.idx[i] = idx[i];
    job.sems[i] = sems[i];
  }
  {
    std::lock_guard<std::mutex> lk(present_mu_);
    present_jobs_.push_back(job);
  }
  {
    static const bool p2x_trace = EnvFlag("XMX_PACE2X_TRACE", false);
    if (p2x_trace) {
      Logf("[p2x-job] t=%.6f seq=%llu count=%u slot=%u", NowSeconds(),
           static_cast<unsigned long long>(job.seq), count, slot);
    }
  }
  present_cv_.notify_one();
  return true;
}

// [pacing2x] 2x 节拍的 present 前等待：维护 pace2x_due_（上一张实际开始时刻 + gap）。
//   gap = src_interval_ms_ / count（count==2 → pair 周期的一半；默认只对 2 帧批生效）。
//   若 worker 被 FIFO 阻塞导致开始晚了：不补发 burst —— 下一张的 due 用本次实际开始重算，
//   所以间隔 = max(gap, 阻塞时间)，不会出现 8.3 + 25 的块。
void Renderer::Pace2xBeforePresent(uint32_t frame, uint32_t count) {
  if (!pace2x_on_ || count != 2) return;
  const double gap_ms = 0.5 * static_cast<double>(src_interval_ms_);
  if (!(gap_ms >= 3.0 && gap_ms <= 60.0)) return;  // 数据不可信（未 set_timing）→ 不节拍
  const double t_enter = NowSeconds();
  const Pace2xStep st = Pace2xDecide(t_enter, pace2x_due_, gap_ms);
  double slept_ms = 0.0;
  if (st.wait_ms > 0.0) {
    for (;;) {
      const double left = pace2x_due_ - NowSeconds();
      if (left <= 0.0) break;
      if (left > 0.0015) Sleep(1);
      else Sleep(0);
    }
    slept_ms = (NowSeconds() - t_enter) * 1000.0;
  }
  const double t_start = NowSeconds();
  const double late_ms = st.late_ms;
  pace2x_due_ = Pace2xNextDue(t_start, gap_ms);  // 下一张：本次实际开始 + gap（不补 burst）
  {
    std::lock_guard<std::mutex> pl(pace_mu_);
    ++p2x_n_;
    p2x_gap_sum_ += gap_ms;
    p2x_sleep_sum_ += slept_ms;
    if (late_ms > 1.0) {
      ++p2x_late_;
      p2x_late_sum_ += late_ms;
    }
  }
  (void)frame;
}

void Renderer::PresentWorkerStart() {
  std::lock_guard<std::mutex> lk(present_mu_);
  present_stop_ = false;
  present_jobs_.clear();
  present_worker_failed_.store(false);
  present_worker_err_.store(0);
  for (auto& d : present_worker_done_) d.store(false);
  present_thread_ = std::thread(&Renderer::PresentWorkerLoop, this);
  present_thread_running_ = true;
  Logf("[present-worker] 线程已启动（vkQueuePresentKHR 异步化；主线程只入队）");
}

// 停止：先让 worker 处理完 present_jobs_ 里已入队的请求（不能丢 sem wait / 已 acquire 的图），
// 再 join。Shutdown/Init/重建（toggle/resize/渲染失败）前调用 —— 不会对已销毁的 swapchain present。
void Renderer::PresentWorkerStop() {
  if (!present_thread_running_) return;
  {
    std::lock_guard<std::mutex> lk(present_mu_);
    present_stop_ = true;
  }
  present_cv_.notify_all();
  if (present_thread_.joinable()) present_thread_.join();
  present_thread_running_ = false;
  present_stop_ = false;
  {
    std::lock_guard<std::mutex> lk(present_mu_);
    present_jobs_.clear();
  }
  Logf("[present-worker] 已排空并停止（join）");
}

void Renderer::PresentWorkerLoop() {
  for (;;) {
    PresentJob job;
    {
      std::unique_lock<std::mutex> lk(present_mu_);
      present_cv_.wait(lk, [this] { return present_stop_ || !present_jobs_.empty(); });
      if (present_jobs_.empty()) {
        if (present_stop_) break;
        continue;
      }
      job = present_jobs_.front();
      present_jobs_.pop_front();
    }
    VkResult err = VK_SUCCESS;
    for (uint32_t i = 0; i < job.count; ++i) {
      Pace2xBeforePresent(i, job.count);
      VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
      pi.waitSemaphoreCount = 1;
      pi.pWaitSemaphores = &job.sems[i];
      pi.swapchainCount = 1;
      pi.pSwapchains = &swapchain_;
      pi.pImageIndices = &job.idx[i];
      const VkResult pr = QueuePresentRecorded(&pi, true, job.seq, i, job.count);
      if (pr != VK_SUCCESS && pr != VK_SUBOPTIMAL_KHR) { err = pr; break; }
    }
    if (err != VK_SUCCESS) {
      if (!present_worker_failed_.exchange(true)) {
        Logf("[present-worker] present 失败: %s（slot=%u）→ 调度重建", vk_result_name(err), job.slot);
      }
      present_worker_err_.store(static_cast<int>(err));
    }
    // done 的含义：该槽的 present 调用已全部返回（无论成功/失败）。失败时 main 下一帧
    // RenderPair 看到 present_worker_failed_ → false → Shutdown/重建。
    present_worker_done_[job.slot].store(true, std::memory_order_release);
  }
}

// 逐张 present（每张等各自的 render 信号量）；失败返回 false。
// worker 开启时只入队（slot 用于 done 标记），否则立即在调用线程 present（旧路径）。
bool Renderer::PresentSwapImages(const uint32_t* idx, const VkSemaphore* signal_sems,
                                 uint32_t count, uint32_t slot) {
  if (present_worker_on_) return EnqueuePresentJob(slot, idx, signal_sems, count);
  for (uint32_t i = 0; i < count; ++i) {
    VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
    pi.waitSemaphoreCount = 1;
    pi.pWaitSemaphores = &signal_sems[i];
    pi.swapchainCount = 1;
    pi.pSwapchains = &swapchain_;
    pi.pImageIndices = &idx[i];
    VkResult pr = QueuePresentRecorded(&pi);
    if (pr == VK_ERROR_OUT_OF_DATE_KHR || pr == VK_ERROR_SURFACE_LOST_KHR) {
      Logf("[vk] present: %s", vk_result_name(pr));
      return false;
    }
    if (pr != VK_SUCCESS && pr != VK_SUBOPTIMAL_KHR) {
      Logf("[vk] present 失败: %s", vk_result_name(pr));
      return false;
    }
  }
  return true;
}

// 录 present 命令缓冲：合成帧先画（时间上更早），真实帧最后（与同步路径一致）。
// t 用调用方快照的 t_base / t_step（async 在 Start 时快照，sync 用当前值）。
// 低帧自适应分数节拍（task-50）：main 对这批 pair 设 t_base=0、src_interval=本对实际 dt
// → t_step=D/dt → 合成帧 t_i = i*D/dt（i=1..frames-1）正好落在显示槽 i 上；真实帧 t=1。
// 60fps@120Hz：t=8.333/16.667=0.5，与旧 t_mode=3 的 1−D/T̄ 完全一致。
bool Renderer::RecordPresentCommands(uint32_t slot, const uint32_t* idx, uint32_t frames,
                                     const PushConstants& pc, float t_base, float t_step) {
  VkCommandBuffer cmd_present = cmd_present_[slot];
  VkDescriptorSet ds = desc_set_[slot];
  VK_CHECK(vkResetCommandBuffer(cmd_present, 0));
  VkCommandBufferBeginInfo pbi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  pbi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  VK_CHECK(vkBeginCommandBuffer(cmd_present, &pbi));
  auto draw = [&](uint32_t img_index, PushConstants&& p) {
    VkRenderPassBeginInfo rbi{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
    rbi.renderPass = render_pass_;
    rbi.framebuffer = framebuffers_[img_index];
    rbi.renderArea = {{0, 0}, extent_};
    vkCmdBeginRenderPass(cmd_present, &rbi, VK_SUBPASS_CONTENTS_INLINE);
    vkCmdBindPipeline(cmd_present, VK_PIPELINE_BIND_POINT_GRAPHICS, interp_pipeline_);
    vkCmdBindDescriptorSets(cmd_present, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe_layout_, 0, 1, &ds,
                            0, nullptr);
    VkViewport vp{0, 0, static_cast<float>(extent_.width), static_cast<float>(extent_.height), 0, 1};
    VkRect2D sc{{0, 0}, extent_};
    vkCmdSetViewport(cmd_present, 0, 1, &vp);
    vkCmdSetScissor(cmd_present, 0, 1, &sc);
    vkCmdPushConstants(cmd_present, pipe_layout_, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(p), &p);
    vkCmdDraw(cmd_present, 3, 1, 0, 0);
    vkCmdEndRenderPass(cmd_present);
  };
  for (uint32_t i = 0; i + 1 < frames; ++i) {
    PushConstants p = pc;
    p.use_flow = 1;
    p.t = std::clamp(t_base + float(i + 1) * t_step, 0.05f, 0.95f);
    draw(idx[i], std::move(p));
  }
  {
    PushConstants p = pc;
    p.use_flow = 0;
    p.t = 1.0f;
    draw(idx[frames - 1], std::move(p));
  }
  VK_CHECK(vkEndCommandBuffer(cmd_present));
  return true;
}

// 调试：XMX_NPU_DUMP_DIR=<dir> 时落盘前 2 对的 npuin/out4（供 python 用 pyov 复算对照）
void Renderer::DumpNpuPairOnce(const float* in0, const float* out4) {
  if (const char* ndump = std::getenv("XMX_NPU_DUMP_DIR")) {
    static int npu_dump_n = 0;
    if (npu_dump_n < 2) {
      ++npu_dump_n;
      const std::string d(ndump);
      auto wr = [&](const char* nm, const void* p, size_t bytes) {
        if (FILE* fp = std::fopen((d + "\\" + nm).c_str(), "wb")) {
          std::fwrite(p, 1, bytes, fp);
          std::fclose(fp);
        }
      };
      const size_t plane = size_t(flow_nw_) * size_t(flow_nh_);
      wr("npuin_e2e.bin", in0, sizeof(float) * size_t(2) * 3 * plane);
      wr("out4_e2e.bin", out4, sizeof(float) * size_t(8) * plane);
      Logf("[ifnet-npu] dumped npuin_e2e.bin/out4_e2e.bin -> %s", ndump);
    }
  }
}

// 该槽上一次 present 的 CB 必须已完成才能复用（DDA 路径靠这里；零拷贝 main 已 TryRetirePresent）
void Renderer::WaitPresentSlot(uint32_t slot) {
  if (present_pending_[slot]) {
    // [present-worker] worker 可能还没把该槽的 present 调用发完（还在队列里/阻塞中）。
    // 先等它把 present 调用全部返回（done），再等 present fence 并回收。
    if (present_worker_on_) {
      while (!present_worker_done_[slot].load(std::memory_order_acquire)) Sleep(0);
    }
    vkWaitForFences(device_, 1, &present_fence_[slot], VK_TRUE, UINT64_MAX);
    vkResetFences(device_, 1, &present_fence_[slot]);
    present_pending_[slot] = false;
  }
}

// [batch-a-2] prev_image_ 懒分配：只有拷贝路径（XMX_PREV_DIRECT=0 / DDA）首次 RecordPrevCopy 时
// 真正用到。desc 初始写的 prev_view_[prev_slot]=VK_NULL_HANDLE（null texture，uPrev 在 have_prev_
// 门控下首次不会被读）；本函数建好后把「下一槽」的 binding 0 补挂到新 view——配对 s 读 prev_image_[s-1]。
bool Renderer::EnsurePrevImage(uint32_t slot, VkCommandBuffer cmd) {
  if (slot >= kSlots) return false;
  if (prev_image_[slot]) return true;
  VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
  ci.imageType = VK_IMAGE_TYPE_2D;
  ci.format = VK_FORMAT_B8G8R8A8_UNORM;
  ci.extent = {width_, height_, 1};
  ci.mipLevels = 1;
  ci.arrayLayers = 1;
  ci.samples = VK_SAMPLE_COUNT_1_BIT;
  ci.tiling = VK_IMAGE_TILING_OPTIMAL;
  ci.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
  ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
  if (vkCreateImage(device_, &ci, nullptr, &prev_image_[slot]) != VK_SUCCESS) return false;
  VkMemoryRequirements req{};
  vkGetImageMemoryRequirements(device_, prev_image_[slot], &req);
  const uint32_t mt = FindHostVisibleMemory(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
  if (mt == UINT32_MAX) { vkDestroyImage(device_, prev_image_[slot], nullptr); prev_image_[slot] = VK_NULL_HANDLE; return false; }
  VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
  ai.allocationSize = req.size;
  ai.memoryTypeIndex = mt;
  if (vkAllocateMemory(device_, &ai, nullptr, &prev_memory_[slot]) != VK_SUCCESS) {
    vkDestroyImage(device_, prev_image_[slot], nullptr);
    prev_image_[slot] = VK_NULL_HANDLE;
    return false;
  }
  if (vkBindImageMemory(device_, prev_image_[slot], prev_memory_[slot], 0) != VK_SUCCESS) return false;  // 保留 mem/img 给 Shutdown 回收
  VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
  vi.image = prev_image_[slot];
  vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
  vi.format = VK_FORMAT_B8G8R8A8_UNORM;
  vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  if (vkCreateImageView(device_, &vi, nullptr, &prev_view_[slot]) != VK_SUCCESS) return false;
  // 新图 UNDEFINED→GENERAL（本 cmd 内先 barrier 再 copy；此图此前无人碰过）
  TransitionImage(cmd, prev_image_[slot], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, 0,
                  VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT,
                  VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
  // 补挂 desc_set_[(slot+1)%kSlots].binding0 = prev_view_[slot]
  const uint32_t nxt = (slot + 1) % kSlots;
  if (desc_set_[nxt]) {
    VkDescriptorImageInfo ii{sampler_, prev_view_[slot], VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    w.dstSet = desc_set_[nxt];
    w.dstBinding = 0;  // uPrev
    w.descriptorCount = 1;
    w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    w.pImageInfo = &ii;
    vkUpdateDescriptorSets(device_, 1, &w, 0, nullptr);
  }
  Logf("[vk] prev_image_[%u] 懒分配 %ux%u（拷贝路径）", slot, width_, height_);
  return true;
}

// 保存当前帧供下一轮做 prev（含 prev_image_ 的写后读屏障，与原路径一致）
void Renderer::RecordPrevCopy(VkCommandBuffer cmd, uint32_t slot) {
  // [opt-gpuwork] prev 直采：uPrev 已由 main 直接绑到上一对渲染帧的池纹理（保活到本对 present
  // 完成）→ 不再拷贝整幅 1920x1080 到 prev_image_（省 8MB 读 + 8MB 写 / 对）。
  if (prev_direct_active_) return;
  if (!EnsurePrevImage(slot, cmd)) {  // [batch-a-2] 分配失败（OOM/设备丢失）→ 跳过本对 prev 存储
    static bool warned = false;
    if (!warned) { warned = true; Logf("[vk] EnsurePrevImage 失败 → 跳过 prev 拷贝（画面将用当前帧兜底）"); }
    return;
  }
  VkImageCopy region{};
  region.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  region.dstSubresource = region.srcSubresource;
  region.extent = {width_, height_, 1};
  vkCmdCopyImage(cmd, capture_image_[slot_tex_[slot]], VK_IMAGE_LAYOUT_GENERAL, prev_image_[slot],
                 VK_IMAGE_LAYOUT_GENERAL, 1, &region);
  TransitionImage(cmd, prev_image_[slot], VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL,
                  VK_ACCESS_TRANSFER_WRITE_BIT,
                  VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
                  VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
}

// 合成帧 t 步长：2x 等速（t=1−D/T̄）由 main 用 XMX_T_MODE=3 传 T̄；其余（mode 0、3x/4x）D/T。
// 低帧分数节拍：main 对这批 pair 设 t_mode=0 并 set_timing(本对实际 dt, D) → 这里返回 D/dt
// （所有 frames=2..8 同一公式；60fps 时 D/dt=0.5 与 t_mode=3 相同）。
// （t_mode 1/2 的末端对齐/均分实验分支已删除。）
float Renderer::FrameTimeStep(uint32_t frames) const {
  const bool have = src_interval_ms_ > 1.0f && display_interval_ms_ > 0.1f;
  if (t_mode_ == 3 && frames == 2 && have) {
    return std::clamp(1.0f - display_interval_ms_ / src_interval_ms_, 0.05f, 0.95f);
  }
  return have ? display_interval_ms_ / src_interval_ms_ : 1.0f / float(frames);
}

// [view-motion] present CB 的 t 基值：等速 2x 取 t_base = 0（t0 = t_step = 1−D/T̄）；
// 3x/4x 与 mode 0 仍 = synth_t_base_（FrameTimeStep = D/T）。
float Renderer::SynthTBase(uint32_t frames) const {
  if (t_mode_ == 3 && frames == 2 && src_interval_ms_ > 1.0f && display_interval_ms_ > 0.1f) {
    return 0.0f;
  }
  return synth_t_base_;
}

// 每帧 push constant 的公共基值（与两条路径原来的初始化逐字段相同）
PushConstants Renderer::BasePushConstants() const {
  PushConstants pc{};
  pc.t = 0.5f;
  pc.width = static_cast<int32_t>(width_);
  pc.height = static_cast<int32_t>(height_);
  pc.inv_width = 1.0f / static_cast<float>(width_);
  pc.inv_height = 1.0f / static_cast<float>(height_);
  pc.flow_div = static_cast<int32_t>(kFlowDiv);
  // [XMX_MEANCAND] Frayxel 均值候选：A3 小位移早退（flowPx<0.5、diff>0.003）不再直接输出
  // cur，而是同位置时间均值 (1-t)*prev(p)+t*cur(p)（t=.5 = (A+B)/2）；默认开，=0 回旧行为。
  // 仿真（176x96 17 cases）：14/17 正收益、3 个不变、0 个变差，均值 +1.95 dB whole。
  static const bool mean_cand_on = EnvFlag("XMX_MEANCAND", true);
  pc.mean_cand = mean_cand_on ? 1 : 0;
  pc.rife = ifnet_rife_ ? 1 : 0;  // [rife-gpu] pad==2 合成分支：纯 mask blend（跳过 A1/A3/res）
  // [ui-ghost] rife 分支的静态高频 UI 守卫（见 interp.frag / UI_GHOST.md）。v11.1 起默认开（1）；XMX_RIFE_UI_GUARD=0 关。
  // 仿真 14-case + 合成静态 HUD：thr .012 / hf .30 / wd .015 → 无 UI 30.231→30.208 dB（−0.023，噪声级），
  // 全 HUD 25.628→27.701 dB / UI 区 21.10→26.39 dB；textlight 28.243→29.151 dB / UI 18.12→23.30 dB。
  static const bool ui_guard_on = EnvFlag("XMX_RIFE_UI_GUARD", true);
  static const float ui_thr = static_cast<float>(EnvDouble("XMX_RIFE_UI_THR", 0.012));
  static const float ui_hf = static_cast<float>(EnvDouble("XMX_RIFE_UI_HF", 0.30));
  static const float ui_wd = static_cast<float>(EnvDouble("XMX_RIFE_UI_WD", 0.015));
  pc.ui_guard = ui_guard_on ? 1 : 0;
  pc.ui_thr = ui_thr;
  pc.ui_hf = ui_hf;
  pc.ui_wd = ui_wd;
  {
    static bool ui_guard_logged = false;
    if (!ui_guard_logged) {
      ui_guard_logged = true;
      Logf("[ui-ghost] XMX_RIFE_UI_GUARD=%d thr=%.3f hf=%.2f wd=%.3f（v11.1 默认开；=0 关）",
           pc.ui_guard, ui_thr, ui_hf, ui_wd);
    }
  }
  return pc;
}

// ================================================================ NPU 异步流水线（NPU_ASYNC）
//
// 同步 MVP：RenderPair 里 submit CB1 → vkWaitForFences 立刻等它。CB1 在队列里排在上一对
//   CB2/present CB 之后；GPU 被游戏占满时这一等就是 20–44 ms（infer 只有 3.1 ms）→ 20–30 对/s。
//
// 异步设计（depth=3，XMX_NPU_DEPTH=2..4 可调；同步 MVP 路径已删除，NPU 只走这条）：
//   每次 RenderPair(frames>1)：
//     1) Start：录 CB1（npuin + prev copy）→ vkQueueSubmit（fence 只挂不等待）→ 入 pending FIFO；
//     2) Finish：等最老 pending 对的 CB1 fence（它在 2 次调用前提交，通常早就完成 → 0 等待）
//                → CPU infer → 重录 CB2（npuout）→ acquire swapchain 图 → present CB → 提交 → present。
//   Start 先于 Finish 提交 → 新 CB1 排在上一对 present 之前，队列里它前面只有更早的 CB1（很小）。
//   在途 pending 槽 = 最近 depth-1 个渲染槽；要求 depth <= 10 - lag，这样采集槽 c=r+lag 不会撞上
//   pending 槽（main 的 TryWaitFence(c) 不会被挂起的 NPU 对挡住）；depth<=4 时 main 的
//   rel_n>=4 强制回收路径也只会遇到已 finish 的 pending 对（不会死等）。
//   pending 期间 NpuSlotPending(slot)=true：TryWaitFence/TryRetirePresent 返回 false，保证
//   WGC 零拷贝纹理/描述符不会被 main 提前复用或 ReleaseTexture；直到 Finish 提交 present。

void Renderer::AbortNpuPending() {
  // OPT_NPU_ASYNC：上一对已提交 CB2/presentCB 但 present 被延迟 → 先 flush，否则它 acquire
  // 的 swapchain 图一直不归还（而且 sem_render 没被消费）。
  if (npu_defer_active_) FlushDeferredPresent();
  const int n = npu_q_n_;
  if (n <= 0) return;
  for (int i = 0; i < n; ++i) {
    const uint32_t s = npu_q_[(npu_q_head_ + i) % kSlots];
    if (fence_pending_[s]) {
      vkWaitForFences(device_, 1, &fence_[s], VK_TRUE, UINT64_MAX);
      vkResetFences(device_, 1, &fence_[s]);
      fence_pending_[s] = false;
    }
    npu_pending_[s].active = false;
  }
  npu_q_head_ = 0;
  npu_q_n_ = 0;
  Logf("[ifnet-npu] 历史重置：丢弃 %d 个 pending NPU 对（不 present，只回收 CB1 fence）", n);
}

// Start：录 CB1（npuin + prev copy）并提交（不等待）；入 pending 队列。
bool Renderer::StartNpuPair(uint32_t frames, uint32_t slot, const PushConstants& pc, float t_step,
                            float t_base, INT64 src_ts) {
  VkCommandBuffer cmd = cmd_[slot];
  VkFence fence = fence_[slot];
  VkDescriptorSet ds = desc_set_[slot];
  if (fence_pending_[slot]) {
    // 防呆：该槽旧 CB2 的 fence 还没回收（main 正常已 TryWaitFence 回收）→ 先收掉
    if (!WaitFence(slot)) return false;
  }
  VK_CHECK(vkResetCommandBuffer(cmd, 0));
  VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  VK_CHECK(vkBeginCommandBuffer(cmd, &bi));
  vkCmdResetQueryPool(cmd, query_pool_[slot], 0, kQueryCount);
  vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, query_pool_[slot], 0);
  {
    // D3D11 已写完共享显存（CPU 等过 EVENT 查询），补一道内存屏障（同原逻辑）
    VkMemoryBarrier hb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    hb.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    hb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_HOST_BIT | VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                         0, 1, &hb, 0, nullptr, 0, nullptr);
  }
  vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, query_pool_[slot], 4);
  RecordIfnetNpuIn(cmd, ds, slot);
  vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, query_pool_[slot], 5);
  vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, query_pool_[slot], 1);
  // 保存当前帧供下一轮做 prev（含 prev_image_ 的写后读屏障，与原路径一致）
  RecordPrevCopy(cmd, slot);
  vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, query_pool_[slot], 2);
  VK_CHECK(vkEndCommandBuffer(cmd));

  VkSubmitInfo s{VK_STRUCTURE_TYPE_SUBMIT_INFO};
  s.commandBufferCount = 1;
  s.pCommandBuffers = &cmd;
  VK_CHECK(vkResetFences(device_, 1, &fence));
  VK_CHECK(QueueSubmitLocked(&s, fence));
  fence_pending_[slot] = true;

  NpuPendingPair& P = npu_pending_[slot];
  P.active = true;
  P.slot = slot;
  P.frames = frames;
  P.pc = pc;
  P.t_step = t_step;
  P.t_base = t_base;
  P.t_submit = NowSeconds();
  P.src_ts = src_ts;  // [lat] 该对源帧时间戳快照（Finish 时设 last_npu_finished_src_ts_）
  npu_q_[(npu_q_head_ + npu_q_n_) % kSlots] = slot;
  ++npu_q_n_;
  return true;
}

// 延迟 present 的 flush：把上一对存下的 frames 张 vkQueuePresentKHR 真正发出去。
bool Renderer::FlushDeferredPresent() {
  if (!npu_defer_active_) return true;
  npu_defer_active_ = false;
  const uint32_t cnt = npu_defer_count_;
  npu_defer_count_ = 0;
  if (cnt == 0) return true;
  return PresentSwapImages(npu_defer_idx_, npu_defer_sems_, cnt, npu_defer_slot_);
}

// Finish：按 FIFO 完成最老的 pending 对。
//   1) 等 CB1 fence；
//   2) 输入 copy + ov_infer_request_start_async（不等待）；
//   3) 执行**上一对**延迟的 PresentSwapImages → 6.5ms 的 vkQueuePresentKHR 阻塞与本次 infer 重叠；
//   4) ov_infer_request_wait（通常已 0ms）+ staging out → out4 memcpy；
//   5) CB2(npuout)/acquire/present CB/submit（同旧逻辑）；
//   6) 本对的 PresentSwapImages 存起来，延迟到下一对 Finish 的 start_async 之后执行
//      （XMX_NPU_DEFER_PRESENT=1/0 覆盖默认；0 = 立即 present）。
bool Renderer::FinishOneNpuPair() {
  if (npu_q_n_ <= 0) return true;
  const uint32_t slot = npu_q_[npu_q_head_];
  NpuPendingPair& P = npu_pending_[slot];
  VkCommandBuffer cmd = cmd_[slot];
  VkCommandBuffer cmd_present = cmd_present_[slot];
  VkFence fence = fence_[slot];
  VkDescriptorSet ds = desc_set_[slot];
  const uint32_t frames = P.frames;
  const double tF0 = NowSeconds();
  // [lowfps-dbg] frames>=5（低帧分数节拍）逐段诊断：排查 8 帧/对时卡在哪一步（env 才打）
  static const bool lowfps_dbg_on = EnvFlag("XMX_LOWFPS_DBG", false);
  const bool lfdbg = lowfps_dbg_on && frames >= 5;
  if (lfdbg) Logf("[lowfps-dbg] Finish enter slot=%u frames=%u q_n=%d defer_act=%d", slot, frames, npu_q_n_, (int)npu_defer_active_);

  // 1) 等 CB1 fence：它在 2 次调用前提交 → 通常早已完成（0 等待）
  const double tw0 = NowSeconds();
  if (fence_pending_[slot]) {
    VK_CHECK(vkWaitForFences(device_, 1, &fence, VK_TRUE, UINT64_MAX));
    vkResetFences(device_, 1, &fence);
    fence_pending_[slot] = false;
  }
  const double wait_ms = (NowSeconds() - tw0) * 1000.0;
  const double age_ms = (tw0 - P.t_submit) * 1000.0;
  if (lfdbg) Logf("[lowfps-dbg] 1) CB1 wait done %.1f ms (age %.1f)", wait_ms, age_ms);

  const float* in0 = static_cast<const float*>(ifnet_npu_in_map_[slot]);
  const float* in1 = in0 + size_t(3) * size_t(flow_nw_) * size_t(flow_nh_);
  float* out4 = static_cast<float*>(ifnet_npu_out_map_[slot]);

  double copy_ms = 0.0, start_ms = 0.0, inferwait_ms = 0.0, outcopy_ms = 0.0, presblk_ms = 0.0;
  double npu_inf_ms = 0.0;

  // 2) 输入 memcpy + start_async（CB1 fence 已过 → npuin 写的 in-buf 对 CPU 可见）
  const double tA0 = NowSeconds();
  bool npu_ok = FlowInferBegin(in0, in1);
  copy_ms = FlowLastCopyMs();
  start_ms = (NowSeconds() - tA0) * 1000.0 - copy_ms;
  if (lfdbg) Logf("[lowfps-dbg] 2) InferBegin ok=%d copy=%.2f", (int)npu_ok, copy_ms);
  // 3) overlap：上一对延迟的 present（6.5ms 阻塞）在 infer 飞行中执行
  const double tP0 = NowSeconds();
  if (npu_defer_active_ && !FlushDeferredPresent()) return false;
  presblk_ms = (NowSeconds() - tP0) * 1000.0;
  last_presblk_ms_ = static_cast<float>(presblk_ms);  // [lowfps-fix] 压力退避信号（每对）
  if (lfdbg) Logf("[lowfps-dbg] 3) FlushDeferredPresent done %.1f ms", presblk_ms);
  if (npu_ok) {
    // 4) wait infer（应 ≈0）+ staging→out4
    npu_ok = FlowInferEnd(out4);
    inferwait_ms = FlowLastWaitMs();
    outcopy_ms = FlowLastOutcopyMs();
    npu_inf_ms = FlowLastInferMs();
  }
  if (lfdbg) Logf("[lowfps-dbg] 4) InferEnd ok=%d wait=%.2f", (int)npu_ok, inferwait_ms);
  if (!npu_ok) {
    static int npu_async_fail_logs = 0;
    if ((npu_async_fail_logs++ % 60) == 0)
      Logf("%s 异步推理失败: %s → 本帧退化输出当前帧（out4 清零: flow=0 mask=0 res=0）",
           ifnet_rife_ ? (ifnet_rife_npu_ ? "[rife-npu]" : "[rife-gpu]") : "[ifnet-npu]",
           FlowInferError());
    std::memset(out4, 0, sizeof(float) * size_t(8) * size_t(flow_nw_) * size_t(flow_nh_));
  }
  DumpNpuPairOnce(in0, out4);
  if (npu_ok) MaybeLogRifeStats(out4);

  // 5) CB2：npuout（out4 → F/M 图）；重录 cmd_[slot]
  const double tc0 = NowSeconds();
  VK_CHECK(vkResetCommandBuffer(cmd, 0));
  VkCommandBufferBeginInfo bi2{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  bi2.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  VK_CHECK(vkBeginCommandBuffer(cmd, &bi2));
  RecordIfnetNpuOut(cmd, ds);
  vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, query_pool_[slot], 3);
  VK_CHECK(vkEndCommandBuffer(cmd));
  const double cb2_ms = (NowSeconds() - tc0) * 1000.0;
  if (lfdbg) Logf("[lowfps-dbg] 5) CB2 recorded %.2f ms", cb2_ms);

  // 6) acquire 本对的 swapchain 图（原逻辑在 RenderPair 开头做；异步化后推迟到 Finish）
  uint32_t idx[kMaxPresentFrames] = {0};
  const double ta0 = NowSeconds();
  if (lfdbg) Logf("[lowfps-dbg] 6) AcquireSwapImages(%u) begin", frames);
  if (!AcquireSwapImages(slot, frames, idx)) return false;
  const double acq_ms = (NowSeconds() - ta0) * 1000.0;
  if (lfdbg) Logf("[lowfps-dbg] 6) AcquireSwapImages done %.1f ms", acq_ms);

  // 7) present CB：合成帧 t 序列在 Start 时已快照（t_step / t_base / pc）
  if (!RecordPresentCommands(slot, idx, frames, P.pc, P.t_base, P.t_step)) return false;
  if (lfdbg) Logf("[lowfps-dbg] 7) RecordPresentCommands(%u) done", frames);

  // 8) 提交 CB2（signal comp_done + fence）→ present CB（等 comp_done + acquire 信号量）
  VkSemaphore comp_done = sem_compute_done_[slot];
  VkSubmitInfo s2{VK_STRUCTURE_TYPE_SUBMIT_INFO};
  s2.commandBufferCount = 1;
  s2.pCommandBuffers = &cmd;
  s2.signalSemaphoreCount = 1;
  s2.pSignalSemaphores = &comp_done;

  VkSemaphore wait_sems[kMaxPresentFrames + 1];
  VkPipelineStageFlags wait_stages[kMaxPresentFrames + 1];
  VkSemaphore signal_sems[kMaxPresentFrames];
  wait_sems[0] = comp_done;
  wait_stages[0] = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
  for (uint32_t i = 0; i < frames; ++i) {
    wait_sems[1 + i] = sem_acquire_[slot][i];
    wait_stages[1 + i] = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    signal_sems[i] = sem_render_[slot][i];
  }
  VkSubmitInfo sp{VK_STRUCTURE_TYPE_SUBMIT_INFO};
  sp.waitSemaphoreCount = 1 + frames;
  sp.pWaitSemaphores = wait_sems;
  sp.pWaitDstStageMask = wait_stages;
  sp.commandBufferCount = 1;
  sp.pCommandBuffers = &cmd_present;
  sp.signalSemaphoreCount = frames;
  sp.pSignalSemaphores = signal_sems;

  VK_CHECK(vkResetFences(device_, 1, &fence));
  VK_CHECK(QueueSubmitLocked(&s2, fence));
  fence_pending_[slot] = true;
  VK_CHECK(QueueSubmitLocked(&sp, present_fence_[slot]));
  MarkPresentPending(slot);
  if (lfdbg) Logf("[lowfps-dbg] 8) CB2+present CB submitted");
  // epoch = 等 CB1 + copy + start + wait infer + outcopy + CB2 录制/acquire/present 录制/提交；
  // 不含与 infer overlap 的 present 阻塞（presblk_ms 单列，[npu-async] 里报）。
  const double epoch_ms = (NowSeconds() - tw0) * 1000.0 - presblk_ms;
  npu_acc_epoch_ms_ += epoch_ms;
  ++npu_epoch_n_;

  // 9) 延迟优化 + async overlap：本对 frames 张 present 存起来，下一对 Finish 的 InferBegin
  //    之后执行（XMX_NPU_DEFER_PRESENT=0 → 立即 present，旧行为）。
  if (npu_defer_present_) {
    for (uint32_t i = 0; i < frames; ++i) {
      npu_defer_idx_[i] = idx[i];
      npu_defer_sems_[i] = signal_sems[i];
    }
    npu_defer_count_ = frames;
    npu_defer_slot_ = slot;
    npu_defer_active_ = true;
  } else {
    if (!PresentSwapImages(idx, signal_sems, frames, slot)) return false;
  }
  if (lfdbg) Logf("[lowfps-dbg] 9) defer=%d done", (int)npu_defer_present_);

  // 10) 统计 + 出队
  npu_acc_infer_ms_ += npu_inf_ms;
  npu_acc_in_ms_ += wait_ms;
  npu_acc_age_ms_ += age_ms;
  if (npu_inf_ms > npu_max_infer_ms_) npu_max_infer_ms_ = npu_inf_ms;
  na_acc_copy_ += copy_ms;
  na_acc_start_ += start_ms;
  na_acc_presblk_ += presblk_ms;
  na_acc_inferwait_ += inferwait_ms;
  na_acc_outcopy_ += outcopy_ms;
  na_acc_cb2_ += cb2_ms;
  na_acc_epoch_ += epoch_ms;
  ++npu_frames_;  // 每 2s 由 main 的 take_npu_stats 读数并清零

  P.active = false;
  npu_q_head_ = (npu_q_head_ + 1) % kSlots;
  --npu_q_n_;

  last_acquire_ms_ = static_cast<float>(acq_ms);
  last_present_ms_ = static_cast<float>((NowSeconds() - tF0) * 1000.0);
  last_wait_ms_ = 0.0f;
  npu_last_finished_src_ts_ = P.src_ts;               // [lat] Start 时快照的源帧时间戳
  if (lfdbg) Logf("[lowfps-dbg] Finish exit slot=%u", slot);
  return true;
}

// 异步版 RenderPair（frames > 1）：Start 当前对 + Finish 最老 pending 对。
bool Renderer::RenderPairNpuAsync(uint32_t frames, uint32_t slot, INT64 src_ts) {
  const double tEntry = NowSeconds();
  static const bool lowfps_dbg_on2 = EnvFlag("XMX_LOWFPS_DBG", false);
  const bool lfdbg = lowfps_dbg_on2 && frames >= 5;
  if (lfdbg) Logf("[lowfps-dbg] RPNpuAsync enter frames=%u slot=%u q_n=%d", frames, slot, npu_q_n_);
  // 注意：NPU 异步路径每对在 Finish 里一次 present 完（含真实帧），不使用 pending_present_*
  // （那三个字段只服务同步路径的分拆呈现，见 vk_renderer.h）。
  // 0) 该槽上一次 present 的 CB 必须已完成才能复用（DDA 路径靠这里；零拷贝 main 已 TryRetirePresent）
  WaitPresentSlot(slot);
  if (lfdbg) Logf("[lowfps-dbg] WaitPresentSlot done");

  // 1) Start 当前对：录 CB1 → 提交，不等 fence
  //    （防呆：该槽还在 pending 流水线里时先按 FIFO 收尾到它空闲——正常 lag/槽序下不会发生）
  while (NpuSlotPending(slot) && npu_q_n_ > 0) {
    if (!FinishOneNpuPair()) return false;
  }
  if (NpuSlotPending(slot)) {
    Logf("[ifnet-npu] 槽 %u 仍在 pending，无法 start", slot);
    return false;
  }
  PushConstants pc = BasePushConstants();
  const float t_step = FrameTimeStep(frames);
  const float t_base = SynthTBase(frames);
  pc.use_flow = 1;
  pc.pad = 2;
  if (!StartNpuPair(frames, slot, pc, t_step, t_base, src_ts)) return false;
  if (lfdbg) Logf("[lowfps-dbg] StartNpuPair done q_n=%d", npu_q_n_);

  // 2) 动态早 Finish（延迟优化）：
  //    - 最老 pending 的 CB1 fence 已 signaled（vkGetFenceStatus，非阻塞）→ 立刻 Finish：
  //      快时有效 depth=2（只隔 1 对 ≈16.7ms slack，比 depth=3 少 1 对延迟）；
  //    - 否则 pending 数 > depth-1 仍按原逻辑兜底 Finish（忙时 depth=3，不掉吞吐）。
  {
    // 2026-12-17：drain 之后 A/B 证明早 Finish 反而更差（drain ON：early 32.1fps vs 关 41.0fps；
    // early 命中率 43.6% → 30% 调用做 2 个 Finish、30% 做 0 个 → 4 张 present 连发 → present 阻塞
    // (>32ms 4%) → WGC 积压 → drain 丢帧 → 正反馈）。故默认关；`XMX_NPU_EARLY=1` 可开回旧行为
    // （按值解析）。适配判据（命中率≥80% 且 CB1 wait<1.5ms）以后再谈。
    static const bool early_allowed = EnvFlag("XMX_NPU_EARLY", false);
    const uint32_t oldest = npu_q_[npu_q_head_];
    const bool early = early_allowed && npu_q_n_ > 0 && fence_pending_[oldest] &&
                       vkGetFenceStatus(device_, fence_[oldest]) == VK_SUCCESS;
    if (early || npu_q_n_ > npu_async_depth_ - 1) {
      if (lfdbg) Logf("[lowfps-dbg] calling FinishOneNpuPair (q_n=%d depth=%d)", npu_q_n_, npu_async_depth_);
      if (!FinishOneNpuPair()) return false;
      if (lfdbg) Logf("[lowfps-dbg] FinishOneNpuPair returned q_n=%d", npu_q_n_);
    }
    // 2b) Finish 之后再补一次「早 Finish」：Finish 本身要 3–8ms（infer 3.3ms + CB2/提交），这段时间里
    //     下一个 pending（1 对前提交的 CB1）往往已经 signaled → 再 Finish 一对，把 pending 从 2 吃回 1
    //     （有效 depth=2：age 33.3→16.7ms）。实测：Start 后立刻查往往还差几 ms（depth=2 实验 wait 5–8ms），
    //     所以只在 Start 处查会永远回不到 Q=1；这里多给一个检查点。
    if (early_allowed) {
      while (npu_q_n_ > 1) {
        const uint32_t o2 = npu_q_[npu_q_head_];
        if (!fence_pending_[o2] || vkGetFenceStatus(device_, fence_[o2]) != VK_SUCCESS) break;
        if (!FinishOneNpuPair()) return false;
      }
    }
  }

  last_gpu_ms_ = static_cast<float>((NowSeconds() - tEntry) * 1000.0);
  last_wait_ms_ = 0.0f;
  have_prev_ = true;
  return true;
}

bool Renderer::RenderPair(uint32_t frames, uint32_t slot, INT64 src_ts) {
  if (!ready_ || slot >= kSlots) return false;
  const double tEntry = NowSeconds();
  if (frames < 1) frames = 1;
  if (frames > kMaxPresentFrames) frames = kMaxPresentFrames;
  if (!have_prev_) frames = 1;  // 首帧没有上一帧可插
  const bool want_synth = frames > 1;
  npu_last_finished_src_ts_ = 0;  // [lat] 仅本次 Finish 的对才有值
  last_presblk_ms_ = 0.0f;        // [lowfps-fix] 仅本次 RenderPair 的 Finish 才记 presblk
  // [present-worker] worker 里 vkQueuePresentKHR 失败（OUT_OF_DATE/DEVICE_LOST 等）：
  // 返回 false → main 走 renderer.Shutdown()/Init(cfg) 重建。异步错误只能这样带回主循环。
  if (present_worker_on_ && present_worker_failed_.load(std::memory_order_acquire)) {
    Logf("[present-worker] 检测到 worker present 失败 (err=%d) → RenderPair 返回 false 触发重建",
         present_worker_err_.load());
    return false;
  }

  // ---- NPU 异步流水线：合成帧走 Start/Finish 双阶段；单帧先收尾 pending 再走原单帧路径 ----
  if (ifnet_active_ && ifnet_npu_) {
    if (!have_prev_ && npu_q_n_ > 0) AbortNpuPending();  // 历史重置/开关切换：丢弃旧 pending 对
    if (frames > 1) return RenderPairNpuAsync(frames, slot, src_ts);
    while (npu_q_n_ > 0) {  // 单帧（mult=1 / 自动 1x）：先把 pending 对按序收尾，再走原单帧路径
      if (!FinishOneNpuPair()) return false;
    }
    // 延迟 present 的最后一对在进入旧单帧（pending_present_ 分拆呈现）路径前先 flush
    if (npu_defer_active_ && !FlushDeferredPresent()) return false;
  }

  VkCommandBuffer cmd = cmd_[slot];
  VkCommandBuffer cmd_present = cmd_present_[slot];
  VkFence fence = fence_[slot];
  VkDescriptorSet ds = desc_set_[slot];

  const double tPres = NowSeconds();
  // 0) 先把上一轮遗留的最后一帧呈现出去：提前一个 vsync 显示，也尽早归还
  //    swapchain 图，让下面的 acquire 更快返回。
  if (pending_present_) {
    VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
    pi.waitSemaphoreCount = 1;
    pi.pWaitSemaphores = &pending_present_sem_;
    pi.swapchainCount = 1;
    pi.pSwapchains = &swapchain_;
    pi.pImageIndices = &pending_present_image_;
    VkResult pr = QueuePresentRecorded(&pi);
    pending_present_ = false;
    if (pr == VK_ERROR_OUT_OF_DATE_KHR || pr == VK_ERROR_SURFACE_LOST_KHR) {
      Logf("[vk] present: %s", vk_result_name(pr));
      return false;
    }
    if (pr != VK_SUCCESS && pr != VK_SUBOPTIMAL_KHR) {
      Logf("[vk] present 失败: %s", vk_result_name(pr));
      return false;
    }
  }
  // 该槽上一次的 present 命令缓冲必须已完成才能复用（10 槽轮转下几乎从不阻塞）
  WaitPresentSlot(slot);

  uint32_t idx[kMaxPresentFrames] = {0};
  if (!AcquireSwapImages(slot, frames, idx)) return false;

  const double t0 = NowSeconds();
  last_acquire_ms_ = static_cast<float>((t0 - tEntry) * 1000.0);
  VK_CHECK(vkResetCommandBuffer(cmd, 0));
  VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  VK_CHECK(vkBeginCommandBuffer(cmd, &bi));

  // GPU 时间戳：0=开始 1=光流后 2=XMX 后 3=合成后；4..11=ifnet 分阶段
  vkCmdResetQueryPool(cmd, query_pool_[slot], 0, kQueryCount);
  vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, query_pool_[slot], 0);

  PushConstants pc = BasePushConstants();

  // D3D11 已写完这块共享显存（CPU 等过 EVENT 查询），这里补一道内存屏障
  VkMemoryBarrier host_barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
  host_barrier.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
  host_barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT;
  vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_HOST_BIT | VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                       1, &host_barrier, 0, nullptr, 0, nullptr);

  const uint32_t hw = (width_ + kFlowDiv - 1) / kFlowDiv;
  const uint32_t hh = (height_ + kFlowDiv - 1) / kFlowDiv;

  // compute 段的写后读屏障：同一图像跨 dispatch / 跨阶段访问必须显式同步
  auto flow_barrier = [&](VkImage img, VkPipelineStageFlags dst_stage) {
    TransitionImage(cmd, img, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL,
                    VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                    VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, dst_stage);
  };

  if (want_synth) {
    if (ifnet_active_) {
      // ---- IFRNet 全网络（XMX 学习型插帧）----
      // 每对帧一次推理 @ 首个合成帧的时间位置（多合成帧共享网络输出，
      // embt 决定流/mask/res 的时间相位）。pad=2 告诉 interp 走 ifnet 合成。
      const float t0_synth = std::clamp(SynthTBase(frames) + FrameTimeStep(frames), 0.05f, 0.95f);
      pc.use_flow = 1;
      pc.pad = 2;
      vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, query_pool_[slot], 4);
      // 走到这里只可能是 GPU/XMX ifnet（NPU 的合成帧在 RenderPairNpuAsync 里走 Start/Finish）。
      RecordIfnet(cmd, ds, slot, t0_synth);
      vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, query_pool_[slot], 1);
    } else {
    // 0) XMX 多级块匹配（int8 矩阵乘）：粗(±24px) -> 细(±6px) -> 精(±1.5px + 亚像素)。
    //    整条搜索链都跑在 XMX 上（原来主力细搜在普通 ALU 的菱形搜索里）。
    //    结果写 flow_ref（xy = 位移，全分辨率像素，精级含亚像素）。
    if (flow_match_pipeline_ != VK_NULL_HANDLE) {
      pc.use_flow = 0;
      vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, flow_match_pipeline_);
      vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe_layout_, 0, 1, &ds,
                              0, nullptr);
      const uint32_t gx = (hw + 31) / 32, gy = (hh + 15) / 16;
      pc.pad = 0;  // 粗级：候选间距 16
      vkCmdPushConstants(cmd, pipe_layout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
      vkCmdDispatch(cmd, gx, gy, 1);
      flow_barrier(flow_ref_image_[slot], VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
      pc.pad = 4;  // 细级：间距 4，以上一级结果为中心
      vkCmdPushConstants(cmd, pipe_layout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
      vkCmdDispatch(cmd, gx, gy, 1);
      flow_barrier(flow_ref_image_[slot], VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
      pc.pad = 1;  // 精级：间距 1 + 抛物线亚像素拟合
      vkCmdPushConstants(cmd, pipe_layout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
      vkCmdDispatch(cmd, gx, gy, 1);
      flow_barrier(flow_ref_image_[slot], VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
      pc.pad = 1;  // flow.comp 进入透传模式
    } else {
      pc.pad = 0;  // 无 XMX：flow.comp 走自己的菱形搜索
    }

    // 1) 光流装配：XMX 路径只透传搜索结果；无 XMX 时这里是完整的菱形搜索
    pc.use_flow = 0;
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, flow_pipeline_);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe_layout_, 0, 1, &ds,
                            0, nullptr);
    vkCmdPushConstants(cmd, pipe_layout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
    // 一个线程负责一个 8x8（半分辨率）块
    vkCmdDispatch(cmd, (hw + 63) / 64, (hh + 63) / 64, 1);
    vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, query_pool_[slot], 1);

    // 2) XMX 精修（有就跑）
    if (refine_pipeline_ != VK_NULL_HANDLE) {
      flow_barrier(flow_image_[slot], VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
      vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, refine_pipeline_);
      vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe_layout_, 0, 1, &ds,
                              0, nullptr);
      pc.use_flow = 1;
      vkCmdPushConstants(cmd, pipe_layout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
      // 每 workgroup 双 tile × 4 行，8 条 coopMatMulAdd
      vkCmdDispatch(cmd, (hw + 31) / 32, (hh + 3) / 4, 1);
      flow_barrier(flow_ref_image_[slot], VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
    } else {
      // 没有 XMX：interp 直接读 flow 图（binding 2 已按路径绑定 flow_image_）
      flow_barrier(flow_image_[slot], VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
    }
    }
  } else {
    // 首帧没有上一帧可插，光流/精修都跳过，但仍要写时间戳占位
    vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, query_pool_[slot], 1);
  }
  // GPU ifnet / 块匹配：ts1=光流结束，ts2=XMX 精修结束，ts3=合成结束。
  vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, query_pool_[slot], 2);

  // 4) 保存当前帧，供下一轮做 prev（放进 compute CB：fence 一 signal，prev 就绪）
  RecordPrevCopy(cmd, slot);

  vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, query_pool_[slot], 3);
  VK_CHECK(vkEndCommandBuffer(cmd));

  // ---- present 命令缓冲：全部 render pass，等 acquire 信号量（vsync 节拍门控）----
  // 合成帧时间位置 = 基值 + 显示节拍相对源帧间隔的相位（动态 t）；源帧间隔未知时退回均分。
  // 合成帧先画（时间上更早），真实帧最后（顺序反了会有微顿 + 多一帧延迟）。
  if (!RecordPresentCommands(slot, idx, frames, pc, SynthTBase(frames), FrameTimeStep(frames)))
    return false;

  // ---- 提交：compute 与 present 拆成两个 SubmitInfo，同一队列按序执行 ----
  // compute 不等 acquire 信号量，fence 完成只代表「GPU 计算 + prev 拷贝」完成，
  // 与垂直同步解耦：等栅栏的时间回归 GPU 真实工作量，而不是 vblank 节拍。
  VkSemaphore comp_done = sem_compute_done_[slot];
  VkSubmitInfo si[2]{};
  si[0].sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
  si[0].commandBufferCount = 1;
  si[0].pCommandBuffers = &cmd;
  si[0].signalSemaphoreCount = 1;
  si[0].pSignalSemaphores = &comp_done;

  VkSemaphore wait_sems[kMaxPresentFrames + 1];
  VkPipelineStageFlags wait_stages[kMaxPresentFrames + 1];
  VkSemaphore signal_sems[kMaxPresentFrames];
  wait_sems[0] = comp_done;
  wait_stages[0] = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
  for (uint32_t i = 0; i < frames; ++i) {
    wait_sems[1 + i] = sem_acquire_[slot][i];
    wait_stages[1 + i] = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    signal_sems[i] = sem_render_[slot][i];
  }

  si[1].sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
  si[1].waitSemaphoreCount = 1 + frames;
  si[1].pWaitSemaphores = wait_sems;
  si[1].pWaitDstStageMask = wait_stages;
  si[1].commandBufferCount = 1;
  si[1].pCommandBuffers = &cmd_present;
  si[1].signalSemaphoreCount = frames;
  si[1].pSignalSemaphores = signal_sems;

  VK_CHECK(vkResetFences(device_, 1, &fence));
  // 拆成两次提交（同一队列按序执行）：
  //   1) compute：不等 acquire，完成即 signal fence_——CPU 等栅栏回归 GPU 真实工作量
  //   2) present：等 compute 完成 + acquire（vsync 节拍），signal 各自的 present fence
  // 一次 vkQueueSubmit 只能挂一个 fence，两次提交才能让两个 fence 各司其职。
  VK_CHECK(QueueSubmitLocked(&si[0], fence));
  fence_pending_[slot] = true;
  VK_CHECK(QueueSubmitLocked(&si[1], present_fence_[slot]));
  MarkPresentPending(slot);

  // 一个 swapchain 每次 present 只能给一个 image，所以逐帧 present（同队列保证顺序）
  // 本次只呈现前面的帧；最后一帧留到下一次 RenderPair 开头。
  // 这样主循环在 RenderPair 之间的采集/等待工作能藏进两次垂直同步之间。
  // [present-worker] worker 开启时整批立即入队（异步，无需分拆呈现/延迟最后一帧）。
  if (present_worker_on_) {
    if (!PresentSwapImages(idx, signal_sems, frames, slot)) return false;
  } else {
    const uint32_t direct = frames > 1 ? frames - 1 : 1;
    if (!PresentSwapImages(idx, signal_sems, direct, slot)) return false;
    if (frames > 1) {
      pending_present_ = true;
      pending_present_sem_ = signal_sems[frames - 1];
      pending_present_image_ = idx[frames - 1];
    }
  }

  last_present_ms_ = static_cast<float>((NowSeconds() - tPres) * 1000.0);
  last_gpu_ms_ = static_cast<float>((NowSeconds() - t0) * 1000.0);
  last_wait_ms_ = 0.0f;
  have_prev_ = true;  // 异步：栅栏等到下一圈 WaitFence 再回收
  return true;
}

bool Renderer::pass_times(float* flow_ms, float* refine_ms, float* render_ms) {
  if (acc_frames_ == 0 && npu_epoch_n_ == 0) return false;
  const double n = double(acc_frames_ > 0 ? acc_frames_ : 1);
  *flow_ms = float(acc_flow_ / n);
  *refine_ms = float(acc_refine_ / n);
  if (ifnet_npu_ && npu_epoch_n_ > 0) {
    // 异步 NPU：CPU 墙钟 epoch = 等 CB1 + infer + CB2 录制/提交（大致是每对的真实成本；
    // GPU 时间戳里的 ts3-ts2 含流水线驻留，不能当"合成"用时这里替换）
    *render_ms = float(npu_acc_epoch_ms_ / double(npu_epoch_n_));
  } else {
    *render_ms = float(acc_render_ / n);
  }
  acc_flow_ = acc_refine_ = acc_render_ = 0.0;
  acc_frames_ = 0;
  npu_acc_epoch_ms_ = 0.0;
  npu_epoch_n_ = 0;
  return true;
}

// NPU 异步流水线统计快照（main 每 2s 取一次并清零）：默认 [perf] 行附带的 NPU 数字来自这里；
// XMX_LOG_VERBOSE=1 时 main 还会打出与旧 [ifnet-npu] / [npu-async] 等价的完整分段。
bool Renderer::take_npu_stats(NpuStats* out) {
  if (!out || npu_frames_ == 0) return false;
  const double n = double(npu_frames_);
  out->n = npu_frames_;
  out->infer_ms = npu_acc_infer_ms_ / n;
  out->infer_max_ms = npu_max_infer_ms_;
  out->cb1_wait_ms = npu_acc_in_ms_ / n;
  out->cb1_age_ms = npu_acc_age_ms_ / n;
  out->epoch_ms = na_acc_epoch_ / n;
  out->copy_ms = na_acc_copy_ / n;
  out->start_ms = na_acc_start_ / n;
  out->inferwait_ms = na_acc_inferwait_ / n;
  out->outcopy_ms = na_acc_outcopy_ / n;
  out->cb2_ms = na_acc_cb2_ / n;
  out->presblk_ms = na_acc_presblk_ / n;
  out->other_ms = out->epoch_ms - out->cb1_wait_ms - out->copy_ms - out->start_ms -
                  out->inferwait_ms - out->outcopy_ms;
  out->depth = npu_async_depth_;
  out->defer = npu_defer_present_;
  // 清零（下一窗重新累计）
  npu_acc_infer_ms_ = npu_acc_in_ms_ = npu_acc_age_ms_ = npu_max_infer_ms_ = 0.0;
  npu_frames_ = 0;
  na_acc_copy_ = na_acc_start_ = na_acc_presblk_ = 0.0;
  na_acc_inferwait_ = na_acc_outcopy_ = na_acc_cb2_ = na_acc_epoch_ = 0.0;
  return true;
}

// ---------------- [rife-gpu]/[rife-npu] 流引擎分派（默认 IFRNet NPU / XMX_FG_BACKEND=rife_gpu|rife_npu → RIFE） ----------------
bool Renderer::FlowInferBegin(const float* in0, const float* in1) {
  return ifnet_rife_ ? rife_gpu_impl_.InferBegin(in0, in1) : ifnet_npu_impl_.InferBegin(in0, in1);
}
bool Renderer::FlowInferEnd(float* out4) {
  return ifnet_rife_ ? rife_gpu_impl_.InferEnd(out4) : ifnet_npu_impl_.InferEnd(out4);
}
bool Renderer::FlowInfer(const float* in0, const float* in1, float* out4) {
  return ifnet_rife_ ? rife_gpu_impl_.Infer(in0, in1, out4) : ifnet_npu_impl_.Infer(in0, in1, out4);
}
// [re9-degrade] NPU idle keep-alive：1x 保持期间每 1.5s 一次零输入小推理（~5ms，走 NPU），
//   避免 idle 5–10s 后首次推理 ~500ms（日志 184645：NPU infer 497.29ms / CB1wait 12.34ms）→
//   2x 探测首对 510ms → present-stall 软复位。只给 RIFE-NPU 用（v11/xmx default）；失败返回 false。
bool Renderer::NpuKeepAlive() {
  if (!ifnet_rife_npu_ || !ifnet_npu_) return false;
  const size_t pix = size_t(flow_nw_) * size_t(flow_nh_);
  if (pix == 0) return false;
  static std::vector<float> in, out;
  if (in.size() < pix * 6) in.assign(pix * 6, 0.0f);
  if (out.size() < pix * 5) out.assign(pix * 5, 0.0f);
  return FlowInfer(in.data(), in.data() + pix * 3, out.data());
}
const char* Renderer::FlowInferError() const {
  return ifnet_rife_ ? rife_gpu_impl_.last_error() : ifnet_npu_impl_.last_error();
}
double Renderer::FlowLastCopyMs() const {
  return ifnet_rife_ ? rife_gpu_impl_.last_copy_ms() : ifnet_npu_impl_.last_copy_ms();
}
double Renderer::FlowLastWaitMs() const {
  return ifnet_rife_ ? rife_gpu_impl_.last_wait_ms() : ifnet_npu_impl_.last_wait_ms();
}
double Renderer::FlowLastOutcopyMs() const {
  return ifnet_rife_ ? rife_gpu_impl_.last_outcopy_ms() : ifnet_npu_impl_.last_outcopy_ms();
}
double Renderer::FlowLastInferMs() const {
  return ifnet_rife_ ? rife_gpu_impl_.last_infer_ms() : ifnet_npu_impl_.last_infer_ms();
}
double Renderer::FlowLastTotalMs() const {
  return ifnet_rife_ ? rife_gpu_impl_.last_total_ms() : ifnet_npu_impl_.last_total_ms();
}

// [rife-gpu]/[rife-npu] 输出统计日志：前 3 对 + 每 240 对一次；flow 是「全分辨率像素」单位（npuout 已乘 sx/sy）。
void Renderer::MaybeLogRifeStats(const float* out4) {
  if (!ifnet_rife_) return;
  const char* rtag = ifnet_rife_npu_ ? "[rife-npu]" : "[rife-gpu]";
  static int rife_stat_n = 0;
  const int n = rife_stat_n++;
  if (n >= 3 && (n % 240) != 0) return;
  const size_t pl = size_t(flow_nw_) * size_t(flow_nh_);
  double sa[4] = {0, 0, 0, 0};
  double msum = 0.0, mmin = 1e30, mmax = -1e30;
  for (size_t i = 0; i < pl; ++i) {
    for (int c = 0; c < 4; ++c) sa[c] += std::abs(double(out4[size_t(c) * pl + i]));
    const double m = out4[size_t(4) * pl + i];
    msum += m;
    if (m < mmin) mmin = m;
    if (m > mmax) mmax = m;
  }
  Logf("%s pair#%d 输出: |flow|=(%.2f %.2f %.2f %.2f)px mask mean=%.4f [%.3f,%.3f] "
       "infer=%.2fms (grid %ux%u)",
       rtag, n, sa[0] / double(pl), sa[1] / double(pl), sa[2] / double(pl), sa[3] / double(pl),
       msum / double(pl), mmin, mmax, FlowLastInferMs(), flow_nw_, flow_nh_);
}

// NPU 模式离线基准（bench=1）：纯 NPU 推理循环 + 完整 GPU 桥接链路
//   CB1(npuin) → 同步等 fence → CPU infer → out-buf → CB2(npuout) → 等 fence
// 打印:
//   [ifnet-bench] 平均 ... | prep ... | enc ... | dec4 ... | ... | out ...  ← gpu_bench.py 兼容格式
//     prep=npuin（提交→fence），enc=NPU infer（CPU 墙钟），out=npuout（提交→fence），
//     dec4=其余（CB2 录制/提交/CPU 往返），dec3/dec2/dec1=0
//   [ifnet-bench] NPU 分段: ...
//   [npu-bench] 平均 ...（纯 NPU 50 次，不含 GPU 桥）
//   XMX_NPU_DUMP_DIR=<dir> 时落盘 npuin.bin / out4.bin（python 数值对照用）
void Renderer::BenchIfnetNpu(int iters) {
  VkCommandBuffer cmd = cmd_[0];
  VkFence fence = fence_[0];
  VkDescriptorSet ds = desc_set_[0];
  if (fence_pending_[0]) WaitFence(0);
  const size_t npu_plane = size_t(flow_nw_) * size_t(flow_nh_);
  const size_t npu_in_floats = 3 * npu_plane;
  const size_t npu_out_floats = 8 * npu_plane;
  const size_t npu_in_total = ifnet_rife_ ? size_t(7) * npu_plane : size_t(2) * npu_in_floats;

  const int n = std::max(iters, 20);
  double tot = 0, t_in = 0, t_inf = 0, t_call = 0, t_copy = 0, t_out = 0, max_inf = 0;
  int nok = 0;
  for (int it = 0; it < n + 3; ++it) {
    // ---- CB1：npuin ----
    vkResetCommandBuffer(cmd, 0);
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(cmd, &bi);
    RecordIfnetNpuIn(cmd, ds, 0);
    vkEndCommandBuffer(cmd);
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cmd;
    const double ta = NowSeconds();
    vkResetFences(device_, 1, &fence);
    if (QueueSubmitLocked(&si, fence) != VK_SUCCESS ||
        vkWaitForFences(device_, 1, &fence, VK_TRUE, UINT64_MAX) != VK_SUCCESS) {
      Logf("[ifnet-bench] npuin 提交/等待失败");
      return;
    }
    const double d_in = (NowSeconds() - ta) * 1000.0;
    const float* in0 = static_cast<const float*>(ifnet_npu_in_map_[0]);
    const float* in1 = in0 + npu_in_floats;
    float* out4 = static_cast<float*>(ifnet_npu_out_map_[0]);
    const bool ok = FlowInfer(in0, in1, out4);
    const double d_inf = FlowLastInferMs();
    const double d_call = FlowLastTotalMs();
    const double d_copy = FlowLastCopyMs();
    if (!ok) {
      Logf("[ifnet-bench] 推理失败: %s", FlowInferError());
      return;
    }
    // ---- CB2：npuout ----
    vkResetCommandBuffer(cmd, 0);
    VkCommandBufferBeginInfo bi2{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi2.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(cmd, &bi2);
    RecordIfnetNpuOut(cmd, ds);
    vkEndCommandBuffer(cmd);
    const double tb = NowSeconds();
    vkResetFences(device_, 1, &fence);
    if (QueueSubmitLocked(&si, fence) != VK_SUCCESS ||
        vkWaitForFences(device_, 1, &fence, VK_TRUE, UINT64_MAX) != VK_SUCCESS) {
      Logf("[ifnet-bench] npuout 提交/等待失败");
      return;
    }
    const double d_out = (NowSeconds() - tb) * 1000.0;
    const double d_tot = (NowSeconds() - ta) * 1000.0;
    if (it >= 3) {
      tot += d_tot; t_in += d_in; t_inf += d_inf; t_call += d_call; t_copy += d_copy; t_out += d_out;
      max_inf = std::max(max_inf, d_inf);
      ++nok;
    }
  }
  vkResetFences(device_, 1, &fence);
  fence_pending_[0] = false;
  const double nn = double(nok > 0 ? nok : 1);
  const double rest = std::max(0.0, tot / nn - t_in / nn - t_call / nn - t_out / nn);
  Logf("[ifnet-bench] 平均 %.2f ms/推理 | prep %.2f | enc %.2f | dec4 %.2f | dec3 0.00 | dec2 0.00 | dec1 0.00 | out %.2f ms (%s)",
       tot / nn, t_in / nn, t_call / nn, rest, t_out / nn,
       ifnet_rife_ ? (ifnet_rife_npu_ ? "rife_npu" : "rife_gpu") : "NPU");
  Logf("[ifnet-bench] NPU 分段: npuin %.2f | infer 调用 %.2f = 输入 memcpy %.2f + ov_infer %.2f (max %.2f) + 其他 %.2f | npuout %.2f | 其他(录制/提交) %.2f ms",
       t_in / nn, t_call / nn, t_copy / nn, t_inf / nn, max_inf,
       (t_call - t_copy - t_inf) / nn, t_out / nn, rest);

  // ---- 纯 NPU 推理循环（不含 GPU 桥）----
  {
    const float* in0 = static_cast<const float*>(ifnet_npu_in_map_[0]);
    const float* in1 = in0 + npu_in_floats;
    float* out4 = static_cast<float*>(ifnet_npu_out_map_[0]);
    for (int i = 0; i < 10; ++i) FlowInfer(in0, in1, out4);
    std::vector<double> ts;
    ts.reserve(50);
    for (int i = 0; i < 50; ++i) {
      FlowInfer(in0, in1, out4);
      ts.push_back(FlowLastInferMs());
    }
    std::vector<double> sorted = ts;
    std::sort(sorted.begin(), sorted.end());
    double sum = 0.0;
    for (double v : ts) sum += v;
    Logf("%s 平均 %.2f ms/推理 | 中位 %.2f | 最小 %.2f | 最大 %.2f (n=50, out4@%ux%u, 纯推理不含 GPU 桥)",
         ifnet_rife_ ? (ifnet_rife_npu_ ? "[rife-npu bench]" : "[rife-gpu bench]") : "[npu-bench]",
         sum / ts.size(),
         sorted[sorted.size() / 2], sorted.front(), sorted.back(), flow_nw_, flow_nh_);
  }

  // ---- 可选：落盘 npuin/out4（python 对同一对输入跑 pyov，验证 npuin 采样→NPU→out4 的语义）----
  if (const char* dump = std::getenv("XMX_NPU_DUMP_DIR")) {
    const std::string dir(dump);
    bool wok = false;
    if (FILE* fp = std::fopen((dir + "\\npuin.bin").c_str(), "wb")) {
      wok = std::fwrite(ifnet_npu_in_map_[0], sizeof(float), npu_in_total, fp) == npu_in_total;
      std::fclose(fp);
    }
    bool wok2 = false;
    if (FILE* fp = std::fopen((dir + "\\out4.bin").c_str(), "wb")) {
      wok2 = std::fwrite(ifnet_npu_out_map_[0], sizeof(float), npu_out_floats, fp) ==
             npu_out_floats;
      std::fclose(fp);
    }
    Logf("[ifnet-bench] dumped npuin.bin / out4.bin -> %s (%s)", dump, (wok && wok2) ? "ok" : "FAIL");
  }
}

// 离线基准：同步跑 iters 次完整 IFRNet 推理（不含采集/呈现），
// 用 CPU 计时 + 分段 GPU 时间戳定位瓶颈。
void Renderer::BenchIfnet(int iters) {
  if (!ready_ || !ifnet_active_) {
    Logf("[ifnet-bench] ifnet 未启用，跳过");
    return;
  }
  if (ifnet_npu_) {
    BenchIfnetNpu(iters);
    return;
  }
  if (iters < 1) iters = 1;
  VkCommandBuffer cmd = cmd_[0];
  VkFence fence = fence_[0];
  // 确保该槽没有在途工作
  if (fence_pending_[0]) {
    vkWaitForFences(device_, 1, &fence, VK_TRUE, UINT64_MAX);
    vkResetFences(device_, 1, &fence);
    fence_pending_[0] = false;
  }
  double total_ms = 0.0;
  double acc[7] = {};
  static constexpr int kMaxMarks = 64;
  double mark_acc[kMaxMarks] = {};
  int mark_n = 0;
  for (int it = 0; it < iters; ++it) {
    bench_stamps_ = true;
    bench_q_ = 12;
    vkResetCommandBuffer(cmd, 0);
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(cmd, &bi);
    vkCmdResetQueryPool(cmd, query_pool_[0], 0, kQueryCount);
    vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, query_pool_[0], 4);
    RecordIfnet(cmd, desc_set_[0], 0, 0.5f);
    vkEndCommandBuffer(cmd);
    const int qmax = bench_q_;
    if (it == 0) mark_n = qmax - 12;
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cmd;
    const double t0 = NowSeconds();
    vkResetFences(device_, 1, &fence);
    QueueSubmitLocked(&si, fence);
    vkWaitForFences(device_, 1, &fence, VK_TRUE, UINT64_MAX);
    total_ms += (NowSeconds() - t0) * 1000.0;
    // 读 4 .. (qmax-1)：包含 8 个阶段点 + 逐 dispatch 打点（0..3 基准里没写，不能一起读）
    const int count = qmax - 4;
    uint64_t ts[kQueryCount] = {};
    VkResult qr = vkGetQueryPoolResults(device_, query_pool_[0], 4, count,
                                        sizeof(uint64_t) * (size_t)count, ts, sizeof(uint64_t),
                                        VK_QUERY_RESULT_64_BIT);
    if (qr == VK_SUCCESS) {
      // ts[0]=start(4), ts[1]=prep(5) ... ts[7]=out(11)；ts[8+i] 是逐 dispatch 打点
      static const int kSeg[7] = {5, 6, 7, 8, 9, 10, 11};
      for (int i = 0; i < 7; ++i) {
        acc[i] += double(ts[kSeg[i] - 4] - ts[kSeg[i] - 5]) * double(ts_period_ms_);
      }
      for (int m = 0; m < mark_n && 8 + m < count; ++m) {
        const uint64_t prev = (m == 0) ? ts[0] : ts[8 + m - 1];
        mark_acc[m] += double(ts[8 + m] - prev) * double(ts_period_ms_);
      }
    }
  }
  bench_stamps_ = false;
  vkResetFences(device_, 1, &fence);
  const double n = double(iters);
  Logf("[ifnet-bench] 平均 %.2f ms/推理 | prep %.2f | enc %.2f | dec4 %.2f | dec3 %.2f | dec2 %.2f | dec1 %.2f | out %.2f ms",
       total_ms / n, acc[0] / n, acc[1] / n, acc[2] / n, acc[3] / n, acc[4] / n, acc[5] / n,
       acc[6] / n);
  if (mark_n > 0) {
    // 逐 dispatch：顺序 = prep0,prep1,prep2, enc(16: img0 lvl0..3 c1,c2, img1 同),
    //   dec4(warp, in, rb1..5, up), dec3(warp, in, rb1..5, up, warp2),
    //   dec2(同 dec3), dec1(同 dec3), out
    char buf[1600];
    int off = snprintf(buf, sizeof(buf), "[ifnet-bench] dispatch(ms):");
    for (int m = 0; m < mark_n && off < (int)sizeof(buf) - 16; ++m) {
      off += snprintf(buf + off, sizeof(buf) - off, " %.2f", mark_acc[m] / n);
    }
    Logf("%s", buf);
  }
}

// [resize] 清掉所有「跨帧/待回收」运行时状态。Shutdown() 与 Init() 都调用：
//   Init 可重入（窗口尺寸变化 → Shutdown→Init 重建同一个 Renderer 实例）。
//   关键 1：present_pending_/fence_pending_ 残留 true，而新建的 present_fence_/fence_ 从未 signal
//           → main 的 `while (!TryRetirePresent(r)) Sleep(0)` 自旋、vkWaitForFences(UINT64_MAX) 死等。
//   关键 2：have_prev_ 残留 true → 拿新分配、未初始化的 prev_image_ 当上一帧插值（花屏）。
//   其余是 NPU 异步队列/延迟统计等跨帧状态。
void Renderer::ResetRuntimeState() {
  // [present-worker] 先排空+join worker（如果还在跑）——之后才允许清状态/销毁句柄。
  PresentWorkerStop();
  fence_pending_.fill(false);
  present_pending_.fill(false);
  for (auto& d : present_worker_done_) d.store(false);
  present_worker_failed_.store(false);
  present_worker_err_.store(0);
  pace2x_due_ = 0.0;
  p2x_n_ = p2x_late_ = 0;
  p2x_gap_sum_ = p2x_sleep_sum_ = p2x_late_sum_ = 0.0;
  pending_present_ = false;
  pending_present_sem_ = VK_NULL_HANDLE;
  pending_present_image_ = 0;
  have_prev_ = false;
  ready_ = false;
  xmx_active_ = false;
  ifnet_active_ = false;
  ifnet_npu_ = false;
  ifnet_gpu_ = false;
  ifnet_rife_ = false;
  ifnet_rife_npu_ = false;
  npu_pending_ = {};
  npu_q_ = {};
  npu_q_head_ = npu_q_n_ = 0;
  npu_last_finished_src_ts_ = 0;
  // 延迟 present 的 idx/sem 与分段统计全部清掉（句柄本身在 Shutdown 里销毁）
  npu_defer_present_ = false;
  npu_defer_active_ = false;
  npu_defer_count_ = 0;
  npu_defer_slot_ = 0;
  for (uint32_t i = 0; i < kMaxPresentFrames; ++i) npu_defer_sems_[i] = VK_NULL_HANDLE;
  na_acc_copy_ = na_acc_start_ = na_acc_presblk_ = 0.0;
  na_acc_inferwait_ = na_acc_outcopy_ = na_acc_cb2_ = na_acc_epoch_ = 0.0;
  // [pace] 跨重建不复用上一代的 present 时刻（否则间隔会算进重建耗时）
  pace_last_present_qpc_ = 0.0;
  pace_intervals_ms_.clear();
  pace_blk_ms_.clear();
  pace_acq_ms_.clear();
  pace_wblk_ms_.clear();
  pace_qwait_ms_.clear();
  pace_swwait_ms_.clear();
  acc_flow_ = acc_refine_ = acc_render_ = 0.0;
  acc_frames_ = 0;
  for (double& v : ifnet_acc_) v = 0.0;
  ifnet_frames_ = 0;
  npu_acc_infer_ms_ = npu_acc_in_ms_ = npu_acc_age_ms_ = npu_acc_epoch_ms_ = 0.0;
  npu_max_infer_ms_ = 0.0;
  npu_frames_ = 0;
  npu_epoch_n_ = 0;
  last_acquire_ms_ = last_present_ms_ = last_wait_ms_ = last_gpu_ms_ = 0.0f;
  last_presblk_ms_ = 0.0f;
}

void Renderer::Shutdown() {
  // [present-worker] 销毁 swapchain/semaphore 前：先把队列里的 present 全部做完并 join
  // （worker 可能正阻塞在 vkQueuePresentKHR；不能对已销毁的 swapchain present）。
  PresentWorkerStop();
  if (device_ == VK_NULL_HANDLE) {
    ifnet_npu_impl_.Shutdown();
    rife_gpu_impl_.Shutdown();
    if (surface_ && instance_) { vkDestroySurfaceKHR(instance_, surface_, nullptr); surface_ = VK_NULL_HANDLE; }
    if (instance_ != VK_NULL_HANDLE) vkDestroyInstance(instance_, nullptr);
    instance_ = VK_NULL_HANDLE;
    surface_ = VK_NULL_HANDLE;
    ResetRuntimeState();
    return;
  }
  vkDeviceWaitIdle(device_);

  for (uint32_t s = 0; s < kSlots; ++s) {
    for (uint32_t i = 0; i < kMaxPresentFrames; ++i) {
      if (sem_acquire_[s][i]) vkDestroySemaphore(device_, sem_acquire_[s][i], nullptr);
      if (sem_render_[s][i]) vkDestroySemaphore(device_, sem_render_[s][i], nullptr);
    }
    if (sem_compute_done_[s]) vkDestroySemaphore(device_, sem_compute_done_[s], nullptr);
    if (fence_[s]) vkDestroyFence(device_, fence_[s], nullptr);
    if (present_fence_[s]) vkDestroyFence(device_, present_fence_[s], nullptr);
    if (query_pool_[s]) vkDestroyQueryPool(device_, query_pool_[s], nullptr);
  }

  if (flow_pipeline_) vkDestroyPipeline(device_, flow_pipeline_, nullptr);
  if (flow_match_pipeline_) vkDestroyPipeline(device_, flow_match_pipeline_, nullptr);
  if (refine_pipeline_) vkDestroyPipeline(device_, refine_pipeline_, nullptr);
  if (interp_pipeline_) vkDestroyPipeline(device_, interp_pipeline_, nullptr);
  if (pipe_layout_) vkDestroyPipelineLayout(device_, pipe_layout_, nullptr);

  for (auto fb : framebuffers_) vkDestroyFramebuffer(device_, fb, nullptr);
  framebuffers_.clear();
  if (render_pass_) vkDestroyRenderPass(device_, render_pass_, nullptr);

  if (desc_pool_) vkDestroyDescriptorPool(device_, desc_pool_, nullptr);
  if (set_layout_) vkDestroyDescriptorSetLayout(device_, set_layout_, nullptr);

  if (sampler_) vkDestroySampler(device_, sampler_, nullptr);

  auto destroy = [&](VkImageView v, VkImage i, VkDeviceMemory m) {
    if (v) vkDestroyImageView(device_, v, nullptr);
    if (i) vkDestroyImage(device_, i, nullptr);
    if (m) vkFreeMemory(device_, m, nullptr);
  };
  for (uint32_t s = 0; s < kSlots; ++s) {
    if (s < (uint32_t)capture_count_) destroy(capture_view_[s], capture_image_[s], capture_memory_[s]);
    destroy(prev_view_[s], prev_image_[s], prev_memory_[s]);
    destroy(flow_view_[s], flow_image_[s], flow_memory_[s]);
    destroy(flow_ref_view_[s], flow_ref_image_[s], flow_ref_memory_[s]);
  }

  if (weights_buffer_) vkDestroyBuffer(device_, weights_buffer_, nullptr);
  if (weights_memory_) vkFreeMemory(device_, weights_memory_, nullptr);

  // ifnet 资源
  if (ifnet_weights_mapped_) vkUnmapMemory(device_, ifnet_weights_mem_);
  if (ifnet_weights_buf_) vkDestroyBuffer(device_, ifnet_weights_buf_, nullptr);
  if (ifnet_weights_mem_) vkFreeMemory(device_, ifnet_weights_mem_, nullptr);
  for (uint32_t s = 0; s < kSlots; ++s) {
    if (ifnet_tensor_buf_[s]) vkDestroyBuffer(device_, ifnet_tensor_buf_[s], nullptr);
    if (ifnet_tensor_mem_[s]) vkFreeMemory(device_, ifnet_tensor_mem_[s], nullptr);
    if (ifnet_aux_buf_[s]) vkDestroyBuffer(device_, ifnet_aux_buf_[s], nullptr);
    if (ifnet_aux_mem_[s]) vkFreeMemory(device_, ifnet_aux_mem_[s], nullptr);
    if (ifnet_split_buf_[s]) vkDestroyBuffer(device_, ifnet_split_buf_[s], nullptr);
    if (ifnet_split_mem_[s]) vkFreeMemory(device_, ifnet_split_mem_[s], nullptr);
    destroy(ifnet_flow_view_[s], ifnet_flow_image_[s], ifnet_flow_memory_[s]);
    destroy(ifnet_mask_view_[s], ifnet_mask_image_[s], ifnet_mask_memory_[s]);
    // NPU 桥接 buffer（常驻映射 → 先 unmap）
    if (ifnet_npu_in_map_[s]) { vkUnmapMemory(device_, ifnet_npu_in_mem_[s]); ifnet_npu_in_map_[s] = nullptr; }
    if (ifnet_npu_out_map_[s]) { vkUnmapMemory(device_, ifnet_npu_out_mem_[s]); ifnet_npu_out_map_[s] = nullptr; }
    if (ifnet_npu_in_buf_[s]) { vkDestroyBuffer(device_, ifnet_npu_in_buf_[s], nullptr); ifnet_npu_in_buf_[s] = VK_NULL_HANDLE; }
    if (ifnet_npu_in_mem_[s]) { vkFreeMemory(device_, ifnet_npu_in_mem_[s], nullptr); ifnet_npu_in_mem_[s] = VK_NULL_HANDLE; }
    if (ifnet_npu_out_buf_[s]) { vkDestroyBuffer(device_, ifnet_npu_out_buf_[s], nullptr); ifnet_npu_out_buf_[s] = VK_NULL_HANDLE; }
    if (ifnet_npu_out_mem_[s]) { vkFreeMemory(device_, ifnet_npu_out_mem_[s], nullptr); ifnet_npu_out_mem_[s] = VK_NULL_HANDLE; }
  }
  if (ifnet_conv_pipeline_) vkDestroyPipeline(device_, ifnet_conv_pipeline_, nullptr);
  if (ifnet_split_pipeline_) vkDestroyPipeline(device_, ifnet_split_pipeline_, nullptr);
  if (ifnet_prep_pipeline_) vkDestroyPipeline(device_, ifnet_prep_pipeline_, nullptr);
  if (ifnet_warp_pipeline_) vkDestroyPipeline(device_, ifnet_warp_pipeline_, nullptr);
  if (ifnet_out_pipeline_) vkDestroyPipeline(device_, ifnet_out_pipeline_, nullptr);
  if (ifnet_npuin_pipeline_) vkDestroyPipeline(device_, ifnet_npuin_pipeline_, nullptr);
  if (ifnet_npuout_pipeline_) vkDestroyPipeline(device_, ifnet_npuout_pipeline_, nullptr);
  ifnet_conv_pipeline_ = ifnet_split_pipeline_ = ifnet_prep_pipeline_ = VK_NULL_HANDLE;
  ifnet_warp_pipeline_ = ifnet_out_pipeline_ = VK_NULL_HANDLE;
  ifnet_npuin_pipeline_ = ifnet_npuout_pipeline_ = VK_NULL_HANDLE;
  ifnet_npu_impl_.Shutdown();
  rife_gpu_impl_.Shutdown();

  if (cmd_pool_) vkDestroyCommandPool(device_, cmd_pool_, nullptr);

  for (auto v : swap_views_) vkDestroyImageView(device_, v, nullptr);
  swap_views_.clear();
  if (swapchain_) vkDestroySwapchainKHR(device_, swapchain_, nullptr);
  if (surface_) vkDestroySurfaceKHR(instance_, surface_, nullptr);

  // [resize] 重建（Shutdown→Init 复用同一个 Renderer 实例）：把所有已销毁的句柄清零。
  // 之前只 destroy 不置空：Init 里 `ci.oldSwapchain = swapchain_` 会拿已销毁的旧 swapchain 去
  // vkCreateSwapchainKHR → 实测在重建时 0xC0000005 崩溃（DDA selftest 复现）。
  swapchain_ = VK_NULL_HANDLE;
  surface_ = VK_NULL_HANDLE;
  flow_pipeline_ = flow_match_pipeline_ = refine_pipeline_ = interp_pipeline_ = VK_NULL_HANDLE;
  pipe_layout_ = VK_NULL_HANDLE;
  render_pass_ = VK_NULL_HANDLE;
  desc_pool_ = VK_NULL_HANDLE;
  set_layout_ = VK_NULL_HANDLE;
  sampler_ = VK_NULL_HANDLE;
  cmd_pool_ = VK_NULL_HANDLE;
  weights_buffer_ = VK_NULL_HANDLE;
  weights_memory_ = VK_NULL_HANDLE;
  ifnet_weights_mapped_ = nullptr;
  ifnet_weights_buf_ = VK_NULL_HANDLE;
  ifnet_weights_mem_ = VK_NULL_HANDLE;
  for (uint32_t s = 0; s < kSlots; ++s) {
    ifnet_tensor_buf_[s] = VK_NULL_HANDLE;
    ifnet_tensor_mem_[s] = VK_NULL_HANDLE;
    ifnet_aux_buf_[s] = VK_NULL_HANDLE;
    ifnet_aux_mem_[s] = VK_NULL_HANDLE;
    ifnet_split_buf_[s] = VK_NULL_HANDLE;
    ifnet_split_mem_[s] = VK_NULL_HANDLE;
    ifnet_flow_view_[s] = VK_NULL_HANDLE;
    ifnet_flow_image_[s] = VK_NULL_HANDLE;
    ifnet_flow_memory_[s] = VK_NULL_HANDLE;
    ifnet_mask_view_[s] = VK_NULL_HANDLE;
    ifnet_mask_image_[s] = VK_NULL_HANDLE;
    ifnet_mask_memory_[s] = VK_NULL_HANDLE;
    capture_view_[s] = VK_NULL_HANDLE;
    capture_image_[s] = VK_NULL_HANDLE;
    capture_memory_[s] = VK_NULL_HANDLE;
    prev_view_[s] = VK_NULL_HANDLE;
    prev_image_[s] = VK_NULL_HANDLE;
    prev_memory_[s] = VK_NULL_HANDLE;
    flow_view_[s] = VK_NULL_HANDLE;
    flow_image_[s] = VK_NULL_HANDLE;
    flow_memory_[s] = VK_NULL_HANDLE;
    flow_ref_view_[s] = VK_NULL_HANDLE;
    flow_ref_image_[s] = VK_NULL_HANDLE;
    flow_ref_memory_[s] = VK_NULL_HANDLE;
    for (uint32_t i = 0; i < kMaxPresentFrames; ++i) {
      sem_acquire_[s][i] = VK_NULL_HANDLE;
      sem_render_[s][i] = VK_NULL_HANDLE;
    }
    sem_compute_done_[s] = VK_NULL_HANDLE;
    fence_[s] = VK_NULL_HANDLE;
    present_fence_[s] = VK_NULL_HANDLE;
    query_pool_[s] = VK_NULL_HANDLE;
  }

  vkDestroyDevice(device_, nullptr);
  device_ = VK_NULL_HANDLE;
  present_queue_ = VK_NULL_HANDLE;
  if (instance_ != VK_NULL_HANDLE) vkDestroyInstance(instance_, nullptr);
  instance_ = VK_NULL_HANDLE;
  // [resize] Shutdown→Init 复用同一个 Renderer 实例重建：清掉所有跨帧/pending/统计状态。
  ResetRuntimeState();
}
