"""
ssgi_benchmark.py가 남긴 로그에서 GPU 시간을 집계한다.

사용:
    python Tools/parse_profilegpu.py <로그 파일> [--match 정규식 ...]

ProfileGPU는 프레임마다 큐(Graphics / Compute / Copy)별 표를 남긴다
(r.ProfileGPU.UnicodeOutput 0):
    - Frame Time : 4.36ms
    | <exclusive> ms | <inclusive> ms |    <들여쓴 이벤트 이름>   |

출력 (캡처별 값의 중앙값 / 최소 / 최대):
  - 큐별 Frame Time (Graphics, Compute)
  - Custom SSGI 패스 ("Custom_SSGI Pipeline", "CustomSSGI_*")와 TSR (참고용)
  - --match: 이름이 정규식에 맞는 Graphics 이벤트의 inclusive 시간 합.
    맞는 이벤트 안에 또 맞는 이벤트가 있으면 바깥 것만 센다 (중복 집계 방지).
"""

import argparse
import re
import statistics
import sys
from collections import OrderedDict

HEADER = re.compile(r"GPU Profile for Frame (\d+) - (\w+) \d+")
FRAME_TIME = re.compile(r"- Frame Time\s*:\s*([\d.]+)ms")
ROW = re.compile(r"\|\s*([\d.]+) ms \|\s*([\d.]+) ms \| (\s*)(.+?)\s*\|?\s*$")


def parse(path):
    """프레임별 {큐: {"frame_time": ms, "rows": [(들여쓰기, 이름, inclusive)]}}"""
    frames = OrderedDict()
    current = None
    with open(path, encoding="utf-8", errors="replace") as f:
        for line in f:
            header = HEADER.search(line)
            if header:
                frame, queue = header.groups()
                current = {"frame_time": None, "rows": []}
                frames.setdefault(frame, {})[queue] = current
                continue
            if current is None:
                continue
            frame_time = FRAME_TIME.search(line)
            if frame_time:
                current["frame_time"] = float(frame_time.group(1))
                continue
            row = ROW.search(line)
            if row:
                current["rows"].append((len(row.group(3)), row.group(4), float(row.group(2))))
    return frames


def outermost_sum(rows, pattern):
    total = 0.0
    matched_indent = None
    for indent, name, inclusive in rows:
        if matched_indent is not None and indent > matched_indent:
            continue  # 이미 센 이벤트의 자식
        matched_indent = None
        if pattern.search(name):
            total += inclusive
            matched_indent = indent
    return total


def summarize(label, values):
    if not values:
        return
    print("{:<40} {:>10.3f} {:>10.3f} {:>10.3f}".format(
        label, statistics.median(values), min(values), max(values)))


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("log")
    parser.add_argument("--match", action="append", default=[],
                        help="Graphics 이벤트 이름 정규식 (여러 번 지정 가능, 각각 따로 집계)")
    args = parser.parse_args()

    frames = parse(args.log)
    graphics = [queues["Graphics"] for queues in frames.values() if "Graphics" in queues]
    if not graphics:
        print("no Graphics captures found")
        return 1

    print("captures: {}".format(len(graphics)))
    print("{:<40} {:>10} {:>10} {:>10}".format("item", "median ms", "min ms", "max ms"))
    for queue in ("Graphics", "Compute"):
        summarize("{} queue frame time".format(queue),
                  [q[queue]["frame_time"] for q in frames.values()
                   if queue in q and q[queue]["frame_time"] is not None])

    # Custom SSGI 패스와 TSR
    names = OrderedDict()
    per_capture = []
    for capture in graphics:
        values = OrderedDict()
        for _, name, inclusive in capture["rows"]:
            if name == "Custom_SSGI Pipeline" or name.startswith("CustomSSGI_") or "TemporalSuperResolution" in name:
                key = "TSR (reference)" if "TemporalSuperResolution" in name else name
                values[key] = values.get(key, 0.0) + inclusive
                names[key] = True
        per_capture.append(values)
    for name in names:
        summarize(name, [v[name] for v in per_capture if name in v])

    for expression in args.match:
        pattern = re.compile(expression)
        summarize("match: " + expression, [outermost_sum(c["rows"], pattern) for c in graphics])
    return 0


if __name__ == "__main__":
    sys.exit(main())
