#!/usr/bin/env python3
"""按统一方式读取日志文件：明文，或 gzip / bzip2 / xz 压缩。"""
import bz2
import gzip
import lzma
import pathlib

_OPENERS = {".gz": gzip.open, ".bz2": bz2.open, ".xz": lzma.open}
_UNSUPPORTED = {".zst"}


class FindErrorError(Exception):
    """sdc-fuzzing 的可预期错误：消息是给用户看的，不输出堆栈。"""


def read_text(path) -> str:
    """读入整个日志文件并返回文本；读不了时抛 FindErrorError。"""
    path = pathlib.Path(path)
    if not path.is_file():
        raise FindErrorError(f"文件不存在: {path}")
    suffix = path.suffix.lower()
    if suffix in _UNSUPPORTED:
        raise FindErrorError(f"不支持的压缩格式: {suffix}（文件 {path}）")
    opener = _OPENERS.get(suffix)
    try:
        if opener is None:
            return path.read_text(encoding="utf-8", errors="replace")
        with opener(path, "rb") as handle:
            return handle.read().decode("utf-8", errors="replace")
    except PermissionError:
        # 无权读取（没有 root 时常见的情形）：单独说明，程序据此在屏幕上提示需要 root 权限
        raise FindErrorError(f"无法读取 {path}: 没有权限（需要 root 权限）") from None
    except (OSError, lzma.LZMAError, EOFError) as exc:
        # 无权读取（没有 root 时常见的情形）、文件损坏、解压失败，都变成可报告的错误
        raise FindErrorError(f"无法读取 {path}: {getattr(exc, 'strerror', None) or exc}") from None
