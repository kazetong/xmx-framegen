// NPU 自测/基准小工具（不依赖 Vulkan / 游戏）：
//   1) 读 cases 目录里的 <name>_img0.bin / <name>_img1.bin（[3,64,112] NCHW f32），
//      用 IfnetNpu 推理，把 out4（flow0[2], flow1[2], mask[1], res[3] 连续 f32）写到
//      <out_dir>\<name>_out4.bin，供 python 与 pyov / PyTorch 参考对比。
//   2) 纯 NPU 推理循环打点：[npu-bench] 平均/中位/最小/最大 ms/推理。
//
// 用法: npu_selftest.exe <model.xml> <openvino_dir> <cases_dir> <out_dir> [iters]
// 构建: 见 build-npu-selftest.ps1（同一把 MinGW g++；只编 ifnet_npu.cpp + 本文件，不链接 OV）。
#include "ifnet_npu.h"
#include "common.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <io.h>
#include <string>
#include <vector>

static bool ReadFloats(const std::wstring& path, std::vector<float>* out, size_t want) {
  FILE* f = nullptr;
  if (_wfopen_s(&f, path.c_str(), L"rb") != 0 || !f) return false;
  out->resize(want);
  const size_t got = fread(out->data(), sizeof(float), want, f);
  fclose(f);
  return got == want;
}

static bool WriteFloats(const std::wstring& path, const float* data, size_t n) {
  FILE* f = nullptr;
  if (_wfopen_s(&f, path.c_str(), L"wb") != 0 || !f) return false;
  const size_t put = fwrite(data, sizeof(float), n, f);
  fclose(f);
  return put == n;
}

static std::wstring Join(const std::wstring& dir, const std::wstring& name) {
  if (dir.empty()) return name;
  if (dir.back() == L'\\' || dir.back() == L'/') return dir + name;
  return dir + L"\\" + name;
}

int wmain(int argc, wchar_t** argv) {
  _setmode(_fileno(stdout), _O_U8TEXT);  // wprintf 的中文按 UTF-8 输出（PowerShell 可读）
  SetConsoleOutputCP(CP_UTF8);
  if (argc < 5) {
    wprintf(L"用法: npu_selftest.exe <model.xml> <openvino_dir> <cases_dir> <out_dir> [iters]\n");
    return 2;
  }
  const std::wstring model = argv[1];
  const std::wstring ovdir = argv[2];
  const std::wstring cases = argv[3];
  const std::wstring outdir = argv[4];
  const int iters = argc > 5 ? _wtoi(argv[5]) : 100;

  const double tInit0 = NowSeconds();
  IfnetNpu npu;
  if (!npu.Init(model.c_str(), ovdir.c_str())) {
    wprintf(L"INIT FAILED: %hs\n", npu.last_error());
    return 1;
  }
  const double init_ms = (NowSeconds() - tInit0) * 1000.0;
  wprintf(L"[selftest] Init 总耗时 %.2f s（含 compile + 预热）\n", init_ms / 1000.0);

  // ---- 1) 数值用例：枚举 cases 目录下 *_img0.bin ----
  int ncase = 0;
  {
    WIN32_FIND_DATAW fd{};
    const std::wstring pat = Join(cases, L"*_img0.bin");
    HANDLE h = FindFirstFileW(pat.c_str(), &fd);
    std::vector<std::wstring> names;
    if (h != INVALID_HANDLE_VALUE) {
      do {
        std::wstring fn = fd.cFileName;
        const std::wstring suf = L"_img0.bin";
        if (fn.size() > suf.size() && fn.compare(fn.size() - suf.size(), suf.size(), suf) == 0) {
          names.push_back(fn.substr(0, fn.size() - suf.size()));
        }
      } while (FindNextFileW(h, &fd));
      FindClose(h);
    }
    std::sort(names.begin(), names.end());
    std::vector<float> img0, img1;
    std::vector<float> out4(static_cast<size_t>(kIfnetNpuOutFloats));
    for (const std::wstring& nm : names) {
      if (!ReadFloats(Join(cases, nm + L"_img0.bin"), &img0, size_t(kIfnetNpuInFloats)) ||
          !ReadFloats(Join(cases, nm + L"_img1.bin"), &img1, size_t(kIfnetNpuInFloats))) {
        wprintf(L"[selftest] 读取用例失败: %ls\n", nm.c_str());
        return 3;
      }
      if (!npu.Infer(img0.data(), img1.data(), out4.data())) {
        wprintf(L"[selftest] 推理失败 %ls: %hs\n", nm.c_str(), npu.last_error());
        return 4;
      }
      double lo[4] = {1e30, 1e30, 1e30, 1e30}, hi[4] = {-1e30, -1e30, -1e30, -1e30};
      for (int p = 0; p < 8; ++p) {
        const int g = p < 2 ? 0 : (p < 4 ? 1 : (p == 4 ? 2 : 3));
        for (int i = 0; i < kIfnetNpuPlane; ++i) {
          const float v = out4[size_t(p) * kIfnetNpuPlane + i];
          lo[g] = std::min(lo[g], double(v));
          hi[g] = std::max(hi[g], double(v));
        }
      }
      wprintf(L"[selftest] case %ls: flow0[%.3f,%.3f] flow1[%.3f,%.3f] mask[%.3f,%.3f] res[%.4f,%.4f]\n",
              nm.c_str(), lo[0], hi[0], lo[1], hi[1], lo[2], hi[2], lo[3], hi[3]);
      if (!WriteFloats(Join(outdir, nm + L"_out4.bin"), out4.data(), out4.size())) {
        wprintf(L"[selftest] 写输出失败: %ls\n", nm.c_str());
        return 5;
      }
      ++ncase;
    }
  }
  wprintf(L"[selftest] 数值用例 %d 个已跑完并写出 out4\n", ncase);

  // ---- 输出 host-ptr 绑定在 out4 指针切换时是否仍然正确（渲染器每槽一份 buffer 轮转）----
  {
    std::vector<float> a, b;
    std::vector<float> o1(static_cast<size_t>(kIfnetNpuOutFloats));
    std::vector<float> o2(static_cast<size_t>(kIfnetNpuOutFloats));
    if (ReadFloats(Join(cases, L"figures_img0.bin"), &a, static_cast<size_t>(kIfnetNpuInFloats)) &&
        ReadFloats(Join(cases, L"figures_img1.bin"), &b, static_cast<size_t>(kIfnetNpuInFloats))) {
      npu.Infer(a.data(), b.data(), o1.data());
      npu.Infer(a.data(), b.data(), o2.data());   // 切换 out4 指针 → 重新绑输出
      npu.Infer(a.data(), b.data(), o1.data());   // 再切回
      double md = 0.0;
      for (size_t i = 0; i < o1.size(); ++i) md = std::max(md, double(std::fabs(o1[i] - o2[i])));
      wprintf(L"[selftest] 输出指针切换 A/B: max diff %.3g (%s)\n", md, md < 1e-6 ? L"OK" : L"MISMATCH");
    }
  }

  // ---- 2) 纯 NPU 推理基准 ----
  {
    std::vector<float> img0(static_cast<size_t>(kIfnetNpuInFloats));
    std::vector<float> img1(static_cast<size_t>(kIfnetNpuInFloats));
    for (size_t i = 0; i < img0.size(); ++i) {
      img0[i] = float((i * 37u) % 251u) / 255.0f;
      img1[i] = float((i * 53u + 11u) % 251u) / 255.0f;
    }
    std::vector<float> out4(static_cast<size_t>(kIfnetNpuOutFloats));
    for (int i = 0; i < 20; ++i) npu.Infer(img0.data(), img1.data(), out4.data());
    std::vector<double> ts;
    ts.reserve(iters);
    for (int i = 0; i < iters; ++i) {
      if (!npu.Infer(img0.data(), img1.data(), out4.data())) {
        wprintf(L"[selftest] 基准推理失败: %hs\n", npu.last_error());
        return 6;
      }
      ts.push_back(npu.last_infer_ms());
    }
    std::vector<double> sorted = ts;
    std::sort(sorted.begin(), sorted.end());
    double sum = 0;
    for (double v : ts) sum += v;
    double sum2 = 0;
    for (double v : ts) sum2 += (v - sum / ts.size()) * (v - sum / ts.size());
    wprintf(L"[npu-bench] n=%d 平均 %.2f ms/推理 | 中位 %.2f | 最小 %.2f | 最大 %.2f | std %.2f\n",
            iters, sum / ts.size(), sorted[sorted.size() / 2], sorted.front(), sorted.back(),
            std::sqrt(sum2 / ts.size()));
    // 同时给出端到端估算（含 2×21504 输入/57344 输出拷贝，不含 GPU 桥）
    const double t0 = NowSeconds();
    for (int i = 0; i < iters; ++i) npu.Infer(img0.data(), img1.data(), out4.data());
    wprintf(L"[npu-bench] wall(含 Python 侧不可见的数据拷贝) %.2f ms/推理\n",
            (NowSeconds() - t0) * 1000.0 / iters);
  }
  npu.Shutdown();
  wprintf(L"[selftest] OK\n");
  return 0;
}
