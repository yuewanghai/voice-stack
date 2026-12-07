#!/usr/bin/env python3
"""分析 16 kHz 输出的质量指标。

用冲激对齐时间轴，然后测三段：
  THD        结构轴 0.6-1.6 s 的 1 kHz 正弦，测 2k/3k/4k/5k 谐波
  ALIAS_9k   结构轴 2.6-3.6 s 的 9 kHz 输入，理想输出≈0；测 7 kHz（镜像位）与全带 RMS
  ALIAS_14k  结构轴 4.6-5.6 s 的 14 kHz 输入，理想输出≈0；测 2 kHz（镜像位）与全带 RMS
  DELAY      冲激峰值相对理想位置（0.5+6.5 s）的偏移，单位 ms

用法: python3 analyze.py <16k.raw> [label]
"""
import sys, struct, math

SR = 16000
REF = 0.5 * 32767.0          # 输入正弦幅度 0.5 对应的 LSB


def goertzel_amp(x, f, sr=SR):
    """返回该频率分量在窗内的幅度（与窗长无关，等价于单点 DFT 的模 ×2/N）。"""
    w = 2.0 * math.pi * f / sr
    cw, sw2 = math.cos(w), math.sin(w)
    coeff = 2.0 * cw
    s1 = s2 = 0.0
    for v in x:
        s0 = v + coeff * s1 - s2
        s2, s1 = s1, s0
    p = s1 * s1 + s2 * s2 - coeff * s1 * s2
    return math.sqrt(max(p, 0.0)) / (len(x) * 0.5)


def db(v, ref=REF):
    return 20.0 * math.log10(max(v, 1e-12) / ref)


def load(path):
    with open(path, 'rb') as f:
        b = f.read()
    n = len(b) // 2
    return list(struct.unpack('<%dh' % n, b[:n * 2]))


def rms(x):
    return math.sqrt(sum(v * v for v in x) / max(len(x), 1))


def main():
    path = sys.argv[1]
    label = sys.argv[2] if len(sys.argv) > 2 else path.split('/')[-1]
    x = load(path)

    # 冲激搜索窗：结构轴 6.2-7.2 s，粗略允许 ±0.6 s 的搜索余量
    lo = int((0.5 + 5.9) * SR)
    hi = min(len(x), int((0.5 + 7.8) * SR))
    peak, pidx = 0, lo
    for i in range(lo, hi):
        if abs(x[i]) > peak:
            peak, pidx = abs(x[i]), i
    ideal = int((0.5 + 6.5) * SR)
    delay_ms = (pidx - ideal) / SR * 1000.0

    def win(t0, t1):
        a = int((0.5 + t0) * SR) + (pidx - ideal)
        b = int((0.5 + t1) * SR) + (pidx - ideal)
        a = max(0, a); b = min(len(x), b)
        return x[a:b]

    thd_w = win(0.6, 1.6)
    h1 = goertzel_amp(thd_w, 1000.0)
    harms = [goertzel_amp(thd_w, 1000.0 * k) for k in (2, 3, 4, 5)]
    thd = math.sqrt(sum(h * h for h in harms)) / max(h1, 1e-12)

    a9 = win(2.6, 3.6)
    a9_mirror = goertzel_amp(a9, 7000.0)
    a9_rms = rms(a9)

    a14 = win(4.6, 5.6)
    a14_mirror = goertzel_amp(a14, 2000.0)
    a14_rms = rms(a14)

    print(f"== {label}")
    print(f"  samples={len(x)} dur={len(x)/SR:.2f}s")
    print(f"  DELAY          {delay_ms:+.2f} ms   (peak={peak})")
    print(f"  THD            {thd*100:.4f}%   ({20*math.log10(max(thd,1e-12)):.1f} dBc)")
    print(f"  1kHz 基波       {db(h1):+.1f} dBFS")
    print(f"  谐波 2k/3k/4k/5k {db(harms[0]):+.1f} / {db(harms[1]):+.1f} / "
          f"{db(harms[2]):+.1f} / {db(harms[3]):+.1f} dBFS")
    print(f"  ALIAS 9k 输入  镜像7k {db(a9_mirror):+.1f} dBFS   全带RMS {db(a9_rms):+.1f} dBFS")
    print(f"  ALIAS 14k 输入 镜像2k {db(a14_mirror):+.1f} dBFS   全带RMS {db(a14_rms):+.1f} dBFS")


if __name__ == '__main__':
    main()
