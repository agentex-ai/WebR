"""Unified adapter contract and Linux process-tree telemetry helpers for webr-bench."""

from __future__ import annotations

import os
import resource
from typing import Any, Dict, Optional


def get_self_peak_rss_mb() -> float:
    """Return peak RSS (VmHWM / ru_maxrss) of current process in MiB."""
    try:
        with open("/proc/self/status", "r", encoding="utf-8") as fh:
            for line in fh:
                if line.startswith("VmHWM:"):
                    kb = int(line.split()[1])
                    return round(kb / 1024.0, 2)
    except OSError:
        pass
    return round(resource.getrusage(resource.RUSAGE_SELF).ru_maxrss / 1024.0, 2)


def _read_proc_table() -> tuple[Dict[int, list], Dict[int, int], Dict[int, int], Dict[int, str]]:
    """Snapshot Linux /proc process tree: (children_map, vmrss_kb, vmhwm_kb, comm_map)."""
    children: Dict[int, list] = {}
    rss_kb: Dict[int, int] = {}
    hwm_kb: Dict[int, int] = {}
    comm_map: Dict[int, str] = {}
    try:
        for entry in os.listdir("/proc"):
            if not entry.isdigit():
                continue
            pid = int(entry)
            try:
                with open(f"/proc/{pid}/status", "r", encoding="utf-8") as fh:
                    ppid = -1
                    vmrss = 0
                    vmhwm = 0
                    name = ""
                    for line in fh:
                        if line.startswith("Name:"):
                            name = line.split(":", 1)[1].strip()
                        elif line.startswith("PPid:"):
                            ppid = int(line.split()[1])
                        elif line.startswith("VmRSS:"):
                            vmrss = int(line.split()[1])
                        elif line.startswith("VmHWM:"):
                            vmhwm = int(line.split()[1])
                    children.setdefault(ppid, []).append(pid)
                    rss_kb[pid] = vmrss
                    hwm_kb[pid] = max(vmhwm, vmrss)
                    comm_map[pid] = name
            except OSError:
                continue
    except OSError:
        pass
    return children, rss_kb, hwm_kb, comm_map


def sum_process_tree_rss_mb(root_pid: Optional[int] = None) -> float:
    """Sum current VmRSS across root_pid and all descendant processes."""
    if root_pid is None:
        root_pid = os.getpid()
    children, rss_kb, _, _ = _read_proc_table()
    if not rss_kb:
        return get_self_peak_rss_mb()

    total_kb = 0
    stack = [root_pid]
    seen = set()
    while stack:
        cur = stack.pop()
        if cur in seen:
            continue
        seen.add(cur)
        total_kb += rss_kb.get(cur, 0)
        stack.extend(children.get(cur, ()))
    return round(total_kb / 1024.0, 2)


def sum_process_tree_hwm_mb(root_pid: Optional[int] = None) -> float:
    """Sum VmHWM across root_pid and all live descendant processes in MiB."""
    if root_pid is None:
        root_pid = os.getpid()
    children, _, hwm_kb, _ = _read_proc_table()
    if not hwm_kb:
        return get_self_peak_rss_mb()

    total_kb = 0
    stack = [root_pid]
    seen = set()
    while stack:
        cur = stack.pop()
        if cur in seen:
            continue
        seen.add(cur)
        total_kb += hwm_kb.get(cur, 0)
        stack.extend(children.get(cur, ()))
    return round(total_kb / 1024.0, 2)


def sum_playwright_browser_only_rss_mb(root_pid: Optional[int] = None) -> float:
    """Sum current VmRSS of browser processes spawned under Playwright, excluding Python & Node driver."""
    if root_pid is None:
        root_pid = os.getpid()
    children, rss_kb, _, comm_map = _read_proc_table()
    if not rss_kb:
        return 0.0

    # Walk descendants of root_pid; skip python/node driver processes themselves, sum everything else
    total_kb = 0
    stack = list(children.get(root_pid, ()))
    seen = {root_pid}
    while stack:
        cur = stack.pop()
        if cur in seen:
            continue
        seen.add(cur)
        cname = comm_map.get(cur, "").lower()
        if not cname.startswith("node") and not cname.startswith("python"):
            total_kb += rss_kb.get(cur, 0)
        stack.extend(children.get(cur, ()))
    return round(total_kb / 1024.0, 2)


def path_size_mb(path: str) -> float:
    """Compute real on-disk file or directory size in MiB."""
    if not path or not os.path.exists(path):
        return 0.0
    if os.path.isfile(path):
        return round(os.path.getsize(path) / (1024.0 * 1024.0), 3)
    total = 0
    for dirpath, _, filenames in os.walk(path):
        for fn in filenames:
            fp = os.path.join(dirpath, fn)
            try:
                if not os.path.islink(fp):
                    total += os.path.getsize(fp)
            except OSError:
                pass
    return round(total / (1024.0 * 1024.0), 3)


def standard_result(
    *,
    supported: bool,
    passed: bool,
    latency_ms: float = 0.0,
    output_bytes: int = 0,
    output_tokens: int = 0,
    raw_html_bytes: int = 0,
    details: Optional[Dict[str, Any]] = None,
    error: Optional[str] = None,
) -> Dict[str, Any]:
    return {
        "supported": bool(supported),
        "passed": bool(passed),
        "latency_ms": round(float(latency_ms), 3),
        "output_bytes": int(output_bytes),
        "output_tokens": int(output_tokens),
        "raw_html_bytes": int(raw_html_bytes),
        "details": details or {},
        "error": error,
    }


class BenchAdapter:
    name: str = "base"
    label: str = "Base Adapter"
    kind: str = "unknown"

    def disk_footprint_mb(self) -> float:
        return 0.0

    def startup(self) -> None:
        return

    def shutdown(self) -> None:
        return

    def run_task(self, task_id: str, base_a: str, base_b: str) -> Dict[str, Any]:
        return standard_result(supported=False, passed=False, error="not implemented")
