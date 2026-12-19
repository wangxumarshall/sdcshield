#!/usr/bin/env python3
"""收集 panic 信息：找到 kdump 转储目录和内核日志文件。"""
import dataclasses
import os
import pathlib

KDUMP_DEFAULT = pathlib.Path("var/crash")


@dataclasses.dataclass(frozen=True)
class Source:
    """一个待读取的日志文件。kind 取 "kdump"、"messages" 或 "user"。"""

    kind: str
    path: pathlib.Path


def _is_dir(path: pathlib.Path) -> bool:
    """没有权限查看的路径（例如某些挂载点）当作不存在，不让程序崩溃。"""
    try:
        return path.is_dir()
    except OSError:
        return False


def _is_file(path: pathlib.Path) -> bool:
    try:
        return path.is_file()
    except OSError:
        return False


def kdump_dir(conf_text, mounts_text=None, root=pathlib.Path("/")) -> list:
    """按 /etc/kdump.conf 的 path 行和挂载表，返回实际存在的 kdump 目录。

    conf_text 为 None（读不到配置）时返回空列表。root 只用于测试。
    """
    if conf_text is None:
        return []
    rel = None
    for line in conf_text.splitlines():
        line = line.strip()
        if not line or line.startswith("#"):
            continue
        parts = line.split(None, 1)
        if len(parts) == 2 and parts[0] == "path":
            rel = parts[1].strip()
            break
    if not rel:
        return []
    if mounts_text is None:
        try:
            mounts_text = pathlib.Path("/proc/mounts").read_text(encoding="utf-8")
        except OSError:
            mounts_text = ""
    rel_slash = rel.lstrip("/")
    candidates = [root / rel_slash]
    if not rel.startswith("/"):
        candidates.append(root / KDUMP_DEFAULT / rel_slash)
    for line in mounts_text.splitlines():
        fields = line.split()
        if len(fields) < 2:
            continue
        mount_slash = fields[1].lstrip("/")
        candidates.append(root / mount_slash / rel_slash)
        if not rel.startswith("/"):
            candidates.append(root / mount_slash / KDUMP_DEFAULT / rel_slash)
    found = []
    for candidate in candidates:
        if _is_dir(candidate) and candidate not in found:
            found.append(candidate)
    return found


def _classify(path: pathlib.Path, explicit: bool):
    name = path.name
    if name == "vmcore":
        return None                      # 转储本体是 ELF，不是文本日志
    if name.startswith("vmcore-dmesg") or "dmesg" in name:
        return "kdump"
    if name.startswith("messages"):
        return "messages"
    return "user" if explicit else None


def discover(roots, unreadable=None) -> list:
    """在给定目录里递归找出日志文件；直接传入的文件一律收下。按路径排序并去重。
    没有权限进入的目录记到 unreadable 列表里（调用方给了列表的话），不让程序崩溃。"""
    found = {}
    for root in roots:
        root = pathlib.Path(root)
        if _is_file(root):
            kind = _classify(root, True)
            if kind:
                found.setdefault(root, Source(kind, root))
            continue
        if not _is_dir(root):
            continue
        def note_error(error):
            # 递归查找时进入不了的目录（多半是没有权限）：记下来交给调用方提示，不能悄悄略过
            if unreadable is not None and isinstance(error, OSError) and error.filename not in unreadable:
                unreadable.append(error.filename)

        for directory, _subdirectories, names in os.walk(root, onerror=note_error):
            for name in names:
                path = pathlib.Path(directory, name)
                if not _is_file(path):
                    continue
                kind = _classify(path, False)
                if kind and path not in found:
                    found[path] = Source(kind, path)
    return [found[key] for key in sorted(found)]
