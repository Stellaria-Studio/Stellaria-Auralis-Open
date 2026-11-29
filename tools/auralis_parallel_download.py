#!/usr/bin/env python3
"""Bounded, resumable HTTP range downloader for large training assets."""

from __future__ import annotations

import argparse
import concurrent.futures
import json
import os
import random
import re
import threading
import time
import urllib.error
import urllib.request
from pathlib import Path


def fail(message: str) -> "None":
    raise SystemExit(message)


def atomic_json(path: Path, value: object) -> None:
    temporary = path.with_suffix(path.suffix + ".tmp")
    temporary.write_text(
        json.dumps(value, ensure_ascii=False, indent=2) + "\n",
        encoding="utf-8",
    )
    temporary.replace(path)


def merged(ranges: list[tuple[int, int]]) -> list[tuple[int, int]]:
    result: list[list[int]] = []
    for start, stop in sorted(ranges):
        if start >= stop:
            continue
        if result and start <= result[-1][1]:
            result[-1][1] = max(result[-1][1], stop)
        else:
            result.append([start, stop])
    return [(start, stop) for start, stop in result]


def missing_ranges(size: int, chunk: int,
                   completed: list[tuple[int, int]]) -> list[tuple[int, int]]:
    done = merged(completed)
    missing: list[tuple[int, int]] = []
    cursor = 0
    for start, stop in done:
        if cursor < start:
            missing.extend(
                (offset, min(start, offset + chunk))
                for offset in range(cursor, start, chunk)
            )
        cursor = max(cursor, stop)
    if cursor < size:
        missing.extend(
            (offset, min(size, offset + chunk))
            for offset in range(cursor, size, chunk)
        )
    return missing


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--url", required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--bytes", type=int, required=True)
    parser.add_argument("--connections", type=int, default=8)
    parser.add_argument("--chunk-mib", type=int, default=64)
    parser.add_argument("--progress", type=Path)
    args = parser.parse_args()
    if not 1 <= args.connections <= 12:
        fail("并发连接数必须在 1–12 之间")
    if not 8 <= args.chunk_mib <= 256:
        fail("分段大小必须在 8–256 MiB 之间")
    if args.bytes <= 0:
        fail("文件大小无效")

    output = args.output.expanduser().resolve()
    output.parent.mkdir(parents=True, exist_ok=True)
    state_path = output.with_suffix(output.suffix + ".ranges.json")
    progress_path = (
        args.progress.expanduser().resolve() if args.progress else None
    )
    completed: list[tuple[int, int]] = []
    if state_path.is_file():
        try:
            state = json.loads(state_path.read_text(encoding="utf-8"))
        except (OSError, json.JSONDecodeError) as error:
            fail(f"断点状态损坏：{error}")
        if (state.get("url") != args.url or
                state.get("expectedBytes") != args.bytes):
            fail("现有断点状态属于不同资产")
        completed = [
            (int(start), int(stop))
            for start, stop in state.get("completedRanges", [])
        ]
    elif output.is_file():
        prefix = output.stat().st_size
        if prefix > args.bytes:
            fail("现有下载文件大于预期大小")
        if prefix:
            completed = [(0, prefix)]

    descriptor = os.open(output, os.O_RDWR | os.O_CREAT, 0o644)
    os.ftruncate(descriptor, args.bytes)
    lock = threading.Lock()
    started = time.monotonic()
    chunk = args.chunk_mib << 20
    initial_downloaded = sum(
        stop - start for start, stop in merged(completed)
    )

    def save_state() -> None:
        ranges = merged(completed)
        atomic_json(state_path, {
            "schema": "stellaria.auralis.range-download.v1",
            "url": args.url,
            "expectedBytes": args.bytes,
            "completedRanges": ranges,
            "completedBytes": sum(stop - start for start, stop in ranges),
        })

    save_state()

    def fetch(byte_range: tuple[int, int]) -> tuple[int, int]:
        start, stop = byte_range
        attempts = 0
        while True:
            attempts += 1
            request = urllib.request.Request(
                args.url,
                headers={
                    "Range": f"bytes={start}-{stop - 1}",
                    "User-Agent": "Stellaria-Auralis-Range-Downloader/1",
                    "Accept-Encoding": "identity",
                },
            )
            try:
                with urllib.request.urlopen(request, timeout=90) as response:
                    if response.status != 206:
                        raise OSError(
                            f"服务器未返回分段响应：HTTP {response.status}"
                        )
                    content_range = response.headers.get("Content-Range", "")
                    match = re.fullmatch(
                        r"bytes (\d+)-(\d+)/(\d+)", content_range,
                    )
                    if (match is None or int(match.group(1)) != start or
                            int(match.group(2)) + 1 != stop or
                            int(match.group(3)) != args.bytes):
                        raise OSError(
                            f"Content-Range 不匹配：{content_range}"
                        )
                    offset = start
                    while offset < stop:
                        block = response.read(min(2 << 20, stop - offset))
                        if not block:
                            raise OSError("分段响应提前结束")
                        os.pwrite(descriptor, block, offset)
                        offset += len(block)
                    return start, stop
            except (OSError, urllib.error.URLError,
                    urllib.error.HTTPError) as error:
                if attempts >= 12:
                    raise RuntimeError(
                        f"分段 {start}-{stop - 1} 下载失败：{error}"
                    ) from error
                retry_after = 0.0
                if isinstance(error, urllib.error.HTTPError):
                    try:
                        retry_after = float(
                            error.headers.get("Retry-After", "0")
                        )
                    except ValueError:
                        retry_after = 0.0
                time.sleep(max(
                    retry_after,
                    min(60.0, 1.5 * (2 ** min(attempts, 5))) +
                    random.random(),
                ))

    try:
        tasks = missing_ranges(args.bytes, chunk, completed)
        with concurrent.futures.ThreadPoolExecutor(
                max_workers=args.connections) as pool:
            futures = {pool.submit(fetch, item): item for item in tasks}
            for future in concurrent.futures.as_completed(futures):
                start, stop = future.result()
                with lock:
                    completed.append((start, stop))
                    save_state()
                    ranges = merged(completed)
                    downloaded = sum(b - a for a, b in ranges)
                    elapsed = max(0.001, time.monotonic() - started)
                    rate = max(
                        0.0, (downloaded - initial_downloaded) / elapsed,
                    )
                    record = {
                        "schema": "stellaria.auralis.dataset-progress.v1",
                        "dataset": output.name,
                        "stage": "download",
                        "progress": downloaded / args.bytes,
                        "message": (
                            f"并发下载 {downloaded / (1 << 30):.2f} / "
                            f"{args.bytes / (1 << 30):.2f} GiB"
                        ),
                        "downloadedBytes": downloaded,
                        "expectedBytes": args.bytes,
                        "connections": args.connections,
                        "instantWindowBytesPerSecond": rate,
                        "updatedAtUnix": time.time(),
                    }
                    if progress_path:
                        atomic_json(progress_path, record)
                    print(json.dumps(record, ensure_ascii=False), flush=True)
        if merged(completed) != [(0, args.bytes)]:
            fail("并发下载完成后仍存在缺失分段")
        os.fsync(descriptor)
    finally:
        os.close(descriptor)
    complete = {
        "schema": "stellaria.auralis.dataset-progress.v1",
        "dataset": output.name,
        "stage": "download-complete",
        "progress": 1.0,
        "message": "并发下载完成，等待内容校验",
        "downloadedBytes": args.bytes,
        "expectedBytes": args.bytes,
        "updatedAtUnix": time.time(),
    }
    if progress_path:
        atomic_json(progress_path, complete)
    print(json.dumps(complete, ensure_ascii=False))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
