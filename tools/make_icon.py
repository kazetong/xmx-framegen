"""生成 xmx_framegen.ico（纯 Python，不依赖 PIL）。

图形：深蓝圆角方块 + 两个错位的白色边框矩形（暗示"两帧之间插一帧"）+ 中间一个亮点。
4x 超采样后降采样，边缘平滑。
"""
import struct
import sys

SIZES = [16, 32, 48, 64, 128, 256]
SS = 4  # 超采样倍数


def lerp(a, b, t):
    return a + (b - a) * t


def rounded_rect(x, y, x0, y0, x1, y1, r):
    """点 (x,y) 是否在圆角矩形内。"""
    if x < x0 or x > x1 or y < y0 or y > y1:
        return False
    cx = min(max(x, x0 + r), x1 - r)
    cy = min(max(y, y0 + r), y1 - r)
    dx, dy = x - cx, y - cy
    return dx * dx + dy * dy <= r * r if (dx or dy) else True


def rect_border(x, y, x0, y0, x1, y1, w, r):
    """边框：在大矩形内、但不在内缩矩形里。"""
    if not rounded_rect(x, y, x0, y0, x1, y1, r):
        return False
    return not rounded_rect(x, y, x0 + w, y0 + w, x1 - w, y1 - w, max(r - w, 0))


def sample(n):
    """返回 n*n 的 float RGBA 列表（0..1）。"""
    out = []
    for py in range(n):
        row = []
        for px in range(n):
            acc = [0.0, 0.0, 0.0, 0.0]
            for sy in range(SS):
                for sx in range(SS):
                    x = (px + (sx + 0.5) / SS) / n
                    y = (py + (sy + 0.5) / SS) / n
                    r, g, b, a = shade(x, y)
                    acc[0] += r * a
                    acc[1] += g * a
                    acc[2] += b * a
                    acc[3] += a
            k = 1.0 / (SS * SS)
            a = acc[3] * k
            if a > 0:
                row.append((acc[0] * k / a, acc[1] * k / a, acc[2] * k / a, a))
            else:
                row.append((0.0, 0.0, 0.0, 0.0))
        out.append(row)
    return out


def shade(x, y):
    """背景：深蓝圆角方块，纵向渐变。"""
    if not rounded_rect(x, y, 0.06, 0.06, 0.94, 0.94, 0.22):
        return (0.0, 0.0, 0.0, 0.0)
    t = (y - 0.06) / 0.88
    r = lerp(0.16, 0.05, t)
    g = lerp(0.32, 0.12, t)
    b = lerp(0.62, 0.30, t)

    # 左框（实一点）
    if rect_border(x, y, 0.20, 0.26, 0.58, 0.74, 0.055, 0.10):
        return (0.92, 0.96, 1.0, 1.0)
    # 右框（半透明，表示"合成出来的那一帧"）
    if rect_border(x, y, 0.42, 0.26, 0.80, 0.74, 0.055, 0.10):
        return (0.55, 0.72, 0.95, 1.0)
    # 中心亮点
    dx, dy = x - 0.5, y - 0.5
    if dx * dx + dy * dy <= 0.055 * 0.055:
        return (1.0, 0.85, 0.35, 1.0)
    return (r, g, b, 1.0)


def make_image(n):
    px = sample(n)
    rows = []
    for y in range(n - 1, -1, -1):  # BMP 自底向上
        row = bytearray()
        for x in range(n):
            r, g, b, a = px[y][x]
            row += bytes((int(b * 255), int(g * 255), int(r * 255), int(a * 255)))
        rows.append(bytes(row))
    pixels = b"".join(rows)

    # AND 掩码：全 0（不透明），按 32 位对齐
    mask_row = ((n + 31) // 32) * 4
    mask = b"\x00" * (mask_row * n)

    header = struct.pack("<IiiHHIIiiII", 40, n, n * 2, 1, 32, 0, len(pixels), 0, 0, 0, 0)
    return header + pixels + mask


def main():
    out = sys.argv[1] if len(sys.argv) > 1 else "xmx_framegen.ico"
    images = [(n, make_image(n)) for n in SIZES]

    data = struct.pack("<HHH", 0, 1, len(images))
    offset = 6 + 16 * len(images)
    entries = b""
    blob = b""
    for n, img in images:
        entries += struct.pack("<BBBBHHII", n % 256, n % 256, 0, 0, 1, 32, len(img), offset)
        blob += img
        offset += len(img)
    with open(out, "wb") as f:
        f.write(data + entries + blob)
    print(f"已生成 {out}（{len(images)} 种尺寸，{len(data + entries + blob)} 字节）")


if __name__ == "__main__":
    main()
