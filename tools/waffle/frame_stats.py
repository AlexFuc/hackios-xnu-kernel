"""Read one boot log. Emit aggregate counters without copying raw device data."""
import argparse
import json
import re
from pathlib import Path

FRAME = re.compile(
    r'MiniIOMobileFramebuffer: (\d+) frames in (\d+) ms \(\d+ a second\), '
    r'(\d+) us each in the driver, after (\d+) us waiting for the GPU .*?'
    r'(\d+) swaps waited for the frame before, (\d+) gave up; (\d+) swaps came a refresh late')
TOUCH = re.compile(r'syna-tcm: (\d+) messages \((\d+) idle, (\d+) bad\), (\d+) touch reports')


def summarize(lines, minimum_fps=30):
    windows = []
    touch = None
    idle_logs = 0
    formats = stops = starts = 0
    for line in lines:
        match = FRAME.search(line)
        if match:
            sample = tuple(map(int, match.groups()))
            n, ms = sample[:2]
            if n and ms and n * 1000 >= ms * minimum_fps:
                windows.append(sample)
        match = TOUCH.search(line)
        if match:
            touch = dict(zip(('messages', 'idle', 'bad_reads', 'reports'), map(int, match.groups())))
        idle_logs += 'tl: cnt 0 0 0 0 0 ' in line
        if 'annibale: camera:' in line:
            formats += bool(re.search(r'stream: (?:sensor \d+ )?format \d+', line))
            starts += 'the graph starts the stream' in line
            stops += 'stream: stop (' in line
    count = sum(row[0] for row in windows)
    display = dict(minimum_fps=minimum_fps, windows=len(windows), frames=count)
    if count:
        display.update(
            fps=round(count * 1000 / sum(row[1] for row in windows), 2),
            max_window_fps=round(max(row[0] * 1000 / row[1] for row in windows), 2),
            driver_us=round(sum(row[0]*row[2] for row in windows)/count),
            gpu_wait_us=round(sum(row[0]*row[3] for row in windows)/count),
            waited=sum(row[4] for row in windows),
            abandoned=sum(row[5] for row in windows),
            late_arrivals=sum(row[6] for row in windows))
    return dict(display=display, touch_last_cumulative=touch,
                camera_log_counts=dict(formats=formats, starts=starts, stops=stops),
                metal_idle_heartbeats=idle_logs)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('log', type=Path)
    parser.add_argument('--minimum-fps', type=int, default=30)
    args = parser.parse_args()
    with args.log.open(encoding='utf-8', errors='replace') as lines:
        print(json.dumps(summarize(lines, args.minimum_fps), indent=2))
