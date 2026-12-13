"""
ssgi_benchmark.py가 남긴 로그에서 Custom SSGI 패스별 GPU 시간을 집계한다.

사용: python Tools/parse_profilegpu.py <로그 파일>

ProfileGPU 표(r.ProfileGPU.UnicodeOutput 0)의 행 형식:
    | <exclusive> ms | <inclusive> ms |    <이벤트 이름>   |
"Custom_SSGI Pipeline"과 그 아래 "CustomSSGI_*" 행만 모아, 캡처별 값의 중앙값을 출력한다.
"""

import re
import statistics
import sys
from collections import OrderedDict

ROW = re.compile(r"\|\s*([\d.]+) ms \|\s*([\d.]+) ms \|\s*(.+?)\s*\|\s*$")


def parse(path):
    captures = []      # 캡처마다 {이름: inclusive ms}
    current = None
    with open(path, encoding="utf-8", errors="replace") as f:
        for line in f:
            if "GPU Profile for Frame" in line:
                current = OrderedDict()
                captures.append(current)
                continue
            match = ROW.search(line)
            if not match or current is None:
                continue
            name = match.group(3)
            if name == "Custom_SSGI Pipeline" or name.startswith("CustomSSGI_") or "TemporalSuperResolution" in name:
                key = "TSR (reference)" if "TemporalSuperResolution" in name else name
                current[key] = current.get(key, 0.0) + float(match.group(2))
    return [c for c in captures if "Custom_SSGI Pipeline" in c]


def main():
    captures = parse(sys.argv[1])
    if not captures:
        print("no Custom_SSGI captures found")
        return 1

    names = list(OrderedDict.fromkeys(name for c in captures for name in c))
    print("captures: {}".format(len(captures)))
    print("{:<32} {:>10} {:>10} {:>10}".format("pass", "median ms", "min ms", "max ms"))
    for name in names:
        values = [c[name] for c in captures if name in c]
        print("{:<32} {:>10.3f} {:>10.3f} {:>10.3f}".format(
            name, statistics.median(values), min(values), max(values)))
    return 0


if __name__ == "__main__":
    sys.exit(main())
