"""把 build/*.spv 内嵌成 C++ 头文件（替代原来的 cmake 脚本）。

用法: python embed_shaders.py <spv目录> <输出头文件>
"""
import os
import sys


def main():
    spv_dir, out_path = sys.argv[1], sys.argv[2]
    files = sorted(f for f in os.listdir(spv_dir) if f.endswith(".spv"))
    if not files:
        print("没有找到 .spv 文件", file=sys.stderr)
        return 1

    parts = [
        "// 自动生成，请勿手改\n",
        "#pragma once\n#include <cstdint>\n#include <cstddef>\n\n",
        "namespace shaders {\n",
    ]
    for f in files:
        stem = f[: -len(".spv")]                 # flow / refine_xmx / interp.vert
        sym = stem.replace(".", "_")             # interp_vert
        data = open(os.path.join(spv_dir, f), "rb").read()
        body = ",".join(f"0x{b:02x}" for b in data)
        parts.append(f"inline constexpr uint8_t {sym}[] = {{{body}}};\n")
        parts.append(f"inline constexpr size_t {sym}_size = sizeof({sym});\n\n")

    parts.append("} // namespace shaders\n")
    with open(out_path, "w", encoding="utf-8") as fp:
        fp.write("".join(parts))
    print(f"已生成 {out_path}（{len(files)} 个着色器）")
    return 0


if __name__ == "__main__":
    sys.exit(main())
