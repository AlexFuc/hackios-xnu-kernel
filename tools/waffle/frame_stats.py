"""Read one boot log, reporting driver completions without dropping slow windows.

The timestamped tl:v records are completion events in the framebuffer driver,
not optical presentation measurements. No raw log text, coordinates, process
names, device identifiers or other unrelated data are emitted.
"""
from __future__ import annotations

import argparse
from collections import defaultdict
from dataclasses import dataclass
import json
import math
import re
from pathlib import Path

FRAME = re.compile(
    r'MiniIOMobileFramebuffer: (\d+) frames in (\d+) ms \(\d+ a second\), '
    r'(\d+) us each in the driver, after (\d+) us waiting for the GPU .*?'
    r'(\d+) swaps waited for the frame before, (\d+) gave up; (\d+) swaps came a refresh late')
TOUCH = re.compile(r'syna-tcm: (\d+) messages \((\d+) idle, (\d+) bad\), (\d+) touch reports')
SHOW = re.compile(r'\btl: v (\d+) ready (\d+) shown (\d+) done (\d+)\s*$')
# Legacy and current trace. Never mistake PID/TID for the timestamp.
SWAP = re.compile(r'\btl: s (\d+)(?: -?\d+ \d+ .+?)? at (\d+)\s*$')
FIRST_FRAME = re.compile(r'\bmilestone: first_frame at (\d+)\.(\d{3}) s \(swap \d+\)')
FIRST_TOUCH = re.compile(r'\bmilestone: first_touch_response at (\d+)\.(\d{3}) s '
                         r'\(touch at (\d+)\.(\d{3}) s, latency (\d+) ms, frame \d+\)')
LOSS = re.compile(r'the log between .* was dropped|kernel log (?:truncated|was truncated)', re.I)
BOOT = re.compile(r'^== XNULOADER run\b')
TRACE_SCOPE = ("Observed driver swap completion/copy events; may include unchanged or "
               "aborted flip paths. Not optical presentation, unique new images or panel FPS.")
WINDOW_SCOPE = ("Logged driver reporting windows only; includes slow windows, but intervals "
                "before a first frame/after the last emitted window are not measured. Driver "
                "late is arrival >1.25 refresh periods and <pause threshold; not all slow frames.")
COUNTS = ('waited', 'abandoned', 'late_arrivals')


@dataclass(frozen=True)
class Frame:
    swap: int
    ready: int
    shown: int
    done: int
    segment: int


def summarize_windows(rows):
    count = sum(row[0] for row in rows)
    span = sum(row[1] for row in rows)
    return dict(
        windows=len(rows), frames=count, reported_window_ms=span,
        fps=round(count * 1000 / span, 2) if span else None,
        max_window_fps=round(max(row[0] * 1000 / row[1] for row in rows), 2) if rows else None,
        driver_us=round(sum(row[0]*row[2] for row in rows)/count) if count else None,
        gpu_wait_us=round(sum(row[0]*row[3] for row in rows)/count) if count else None,
        waited=sum(row[4] for row in rows) if rows else None,
        abandoned=sum(row[5] for row in rows) if rows else None,
        late_arrivals=sum(row[6] for row in rows) if rows else None)


def timing(values):
    """Raw integer microsecond measurements only, nearest-rank percentiles."""
    s = sorted(values)
    n = len(s)
    def p(k):
        return round(s[max(0, (k*n + 99)//100 - 1)] / 1000, 3) if n else None
    out = dict(count=n, p50_ms=p(50), p95_ms=p(95), p99_ms=p(99),
               max_ms=round(s[-1]/1000, 3) if n else None)
    for limit, key in ((8330, '8_33ms'), (16670, '16_67ms')):
        count = sum(x > limit for x in s)
        out['over_'+key] = dict(count=count if n else None,
                                percent=round(100*count/n, 2) if n else None)
    return out


def completion_gaps(frames):
    # No interpolation across known loss, malformed data or clock/boot changes.
    return [b.done-a.done for a,b in zip(frames, frames[1:])
            if a.segment == b.segment and b.done >= a.done]


def parse_interval(text):
    try:
        a, b = text.split(':')
        if not a.isdecimal() or not b.isdecimal():
            raise ValueError()
        start, end = int(a), int(b)
    except ValueError:
        raise argparse.ArgumentTypeError('expected START_US:END_US on kernel monotonic clock') from None
    if start < 0 or end <= start or end > 2**63-1:
        raise argparse.ArgumentTypeError('require 0 <= START_US < END_US < 2^63')
    return start, end


def parse_window(text):
    try:
        a, b = text.split(':')
        if not a.isdecimal() or not b.isdecimal():
            raise ValueError()
        start, end = int(a), int(b)
    except ValueError:
        raise argparse.ArgumentTypeError('expected FIRST:LAST 1-based valid report windows') from None
    if start < 1 or start > end:
        raise argparse.ArgumentTypeError('require 1 <= FIRST <= LAST')
    return start, end


def unique_value(values):
    return next(iter(values)) if len(values) == 1 else None


def summarize(lines, minimum_fps=30, active_intervals=(), active_windows=()):
    if not math.isfinite(minimum_fps) or minimum_fps < 0:
        raise ValueError('minimum_fps must be finite and nonnegative')
    windows, frames = [], []
    touch = None
    idle_logs = formats = stops = starts = 0
    swaps = defaultdict(set)
    frame_ids = defaultdict(int)
    seen_frames = set()
    boot_markers = duplicate_frames = invalid_frames = invalid_windows = invalid_swaps = 0
    missing_log_markers = regressions = segment = 0
    first_frame, first_touch = set(), set()
    last_done = None
    for line in lines:
        match = FRAME.search(line)
        if match:
            sample = tuple(map(int, match.groups()))
            if sample[1] > 0:
                windows.append(sample)     # No minimum-fps cut in headline.
            else:
                invalid_windows += 1
        if match := TOUCH.search(line):
            touch = dict(zip(('messages', 'idle', 'bad_reads', 'reports'), map(int, match.groups())))
        if LOSS.search(line):
            missing_log_markers += 1
            segment += 1
        if BOOT.search(line):
            boot_markers += 1
            if boot_markers > 1:
                segment += 1
                last_done = None
        if match := FIRST_FRAME.search(line):
            first_frame.add(int(match[1])*1000+int(match[2]))
        if match := FIRST_TOUCH.search(line):
            t = tuple(map(int, match.groups()))
            response = t[0]*1000+t[1]
            posted = t[2]*1000+t[3]
            if 0 <= posted <= response and abs(response-posted-t[4]) <= 1:
                first_touch.add((response, posted, t[4]))
        if 'tl: v ' in line:
            match = SHOW.search(line)
            if not match:
                invalid_frames += 1
                segment += 1
                continue
            swap, ready, shown, done = map(int, match.groups())
            if not (0 < ready <= shown <= done < 2**63):
                invalid_frames += 1
                segment += 1
                continue
            # Mirrored logs can repeat exactly identical timestamped events.
            key = (swap, ready, shown, done)
            if key in seen_frames:
                duplicate_frames += 1
                continue
            seen_frames.add(key)
            if last_done is not None and done < last_done:
                # A reordered/cross-boot clock cannot be fixed by sorting.
                regressions += 1
                segment += 1
            frames.append(Frame(swap, ready, shown, done, segment))
            frame_ids[swap] += 1
            last_done = done
        if 'tl: s ' in line:
            match = SWAP.search(line)
            if not match:
                invalid_swaps += 1
            else:
                sid, ts = map(int, match.groups())
                if 0 < ts < 2**63:
                    swaps[sid].add((ts, segment))
                else:
                    invalid_swaps += 1
        idle_logs += 'tl: cnt 0 0 0 0 0 ' in line
        if 'annibale: camera:' in line:
            formats += bool(re.search(r'stream: (?:sensor \d+ )?format \d+', line))
            starts += 'the graph starts the stream' in line
            stops += 'stream: stop (' in line
    filtered = [row for row in windows if row[0]*1000 >= row[1]*minimum_fps]
    display = summarize_windows(windows)
    display.update(scope=WINDOW_SCOPE, invalid_windows=invalid_windows,
                   threshold_filtered=dict(minimum_fps=minimum_fps,
                                           excluded_windows=len(windows)-len(filtered),
                                           scope='Secondary selected high-rate windows only; not perceived FPS.',
                                           **summarize_windows(filtered)))

    mixed_clock = regressions > 0 or boot_markers > 1
    if boot_markers > 1:
        display["scope"] += " Multiple explicit boots detected; combined windows are not one run."
    known_loss = bool(missing_log_markers or invalid_frames)

    def paired(chosen):
        # One unique submission and completion for each swap ID, same boot,
        # monotone timestamps. Ambiguous/reused IDs, incomplete traces, and
        # reverse times cannot produce a latency sample.
        pairs = []
        for f in chosen:
            candidates = swaps.get(f.swap, ())
            if not mixed_clock and frame_ids[f.swap] == 1 and len(candidates) == 1:
                submitted, submit_segment = next(iter(candidates))
                if submit_segment == f.segment and submitted <= f.ready <= f.shown <= f.done:
                    pairs.append(f.done-submitted)
        return dict(unpaired_completions=len(chosen)-len(pairs),
                    scope='Unique matching swap submission to driver completion; not input-to-present.',
                    **timing(pairs))

    def clock_coverage(start, end):
        if mixed_clock:
            return 'ambiguous_clock'
        if not frames:
            return 'no_timestamped_trace'
        if known_loss:
            return 'known_loss_or_invalid_records'
        if min(f.done for f in frames) <= start and max(f.done for f in frames) >= end:
            return 'boundary_bracketed_observed_only'
        return 'unbracketed_edges'

    active = []
    for start, end in active_intervals:
        if not isinstance(start, int) or not isinstance(end, int) or not 0 <= start < end <= 2**63-1:
            raise ValueError('invalid active interval')
        scope = clock_coverage(start, end)
        usable = not mixed_clock and bool(frames)
        chosen = [f for f in frames if start <= f.done < end] if usable else []
        # The denominator is the user's FULL interval, never the span only
        # between surviving fast frames. A partial capture is only a lower
        # bound on observed events; don't imply 0 FPS without trace evidence.
        observed = len(chosen) if usable and (chosen or scope == "boundary_bracketed_observed_only") else None
        rate = round(observed*1_000_000/(end-start), 2) if observed is not None else None
        active.append(dict(start_us=start, end_us=end, interval_ms=(end-start)/1000,
                           coverage=scope, observed_completions=observed,
                           observed_completion_rate_fps=rate,
                           start_to_first_observed_ms=(chosen[0].done-start)/1000 if chosen else None,
                           last_observed_to_end_ms=(end-chosen[-1].done)/1000 if chosen else None,
                           completion_gaps=timing(completion_gaps(chosen)),
                           swap_to_driver_completion=paired(chosen),
                           waited=None, abandoned=None, late_arrivals=None,
                           counter_scope='Reporting windows are untimestamped; cannot assign counts to this interval.',
                           scope=TRACE_SCOPE))

    marked_windows = []
    for first, last in active_windows:
        if not isinstance(first, int) or not isinstance(last, int) or not 1 <= first <= last <= len(windows):
            raise ValueError('active window indices outside available valid reports')
        # Explicit ordinal selection, use all windows in the selected range.
        marked_windows.append(dict(first_report_window=first, last_report_window=last,
                                   scope=WINDOW_SCOPE, **summarize_windows(windows[first-1:last])))

    boot_frame_ms = unique_value(first_frame) if not mixed_clock else None
    touch_response = unique_value(first_touch) if not mixed_clock else None
    return dict(
        display=display,
        timestamped_trace=dict(scope=TRACE_SCOPE, completion_events=len(frames),
            deduplicated_completions=duplicate_frames, invalid_completion_records=invalid_frames,
            invalid_submission_records=invalid_swaps, boot_markers=boot_markers,
            missing_log_markers=missing_log_markers, clock_regressions=regressions,
            completion_gaps=timing(completion_gaps(frames)) if not mixed_clock else timing([]),
            swap_to_driver_completion=paired(frames)),
        active_intervals=active, active_report_windows=marked_windows,
        milestones=dict(
            first_frame_driver_monotonic_ms=boot_frame_ms,
            first_frame_scope='Direct driver first-frame milestone; null if missing or ambiguous.',
            first_touch_counter_observation_ms=touch_response[2] if touch_response else None,
            first_touch_scope='Kernel polling detected frame counter advancing after first touch, not causally attributed or optical.',
            input_to_present_ms=None,
            input_to_present_scope='No explicit causal input-to-present pairing or physical presentation timestamp in this trace.'),
        touch_last_cumulative=touch,
        camera_log_counts=dict(formats=formats, starts=starts, stops=stops),
        metal_idle_heartbeats=idle_logs)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('log', type=Path)
    parser.add_argument('--minimum-fps', type=float, default=30,
                        help='secondary filtered metric only (headline never filtered)')
    parser.add_argument('--active-us', action='append', type=parse_interval, default=[],
                        metavar='START_US:END_US', help='operator-marked half-open monotonic interval (repeatable)')
    parser.add_argument('--active-windows', action='append', type=parse_window, default=[],
                        metavar='FIRST:LAST', help='operator-marked inclusive 1-based valid reporting-window range')
    args = parser.parse_args(argv)
    try:
        with args.log.open(encoding='utf-8', errors='replace') as lines:
            summary = summarize(lines, args.minimum_fps, args.active_us, args.active_windows)
    except (OSError, ValueError) as exc:
        parser.error(str(exc))
    print(json.dumps(summary, indent=2, allow_nan=False))


if __name__ == '__main__':
    main()
