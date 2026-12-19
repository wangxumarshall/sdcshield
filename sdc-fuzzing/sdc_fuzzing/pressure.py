#!/usr/bin/env python3
"""三种压力模块的 C++ 代码片段。

这三种方法已由用户在其他机器上验证有效，作为固定配料直接采用：
  P1  同一地址连续多次写入
  P2  解引用之前，多次把算出的地址与预期的地址比对
  P3  把黄金值比较移出循环，按固定时间间隔比较，每段运行结束前再做一次最终比较

片段里用到的变量由生成的用例提供（见 generate.py）：
  state->actual / state->expected   两个等长的 uint64_t 缓冲区（真实值与黄金值）
  fe_composed / fe_expected         算出的地址与预期的地址
  fe_check(test)                    一次黄金值比较
"""
from __future__ import annotations

import dataclasses

P1_BASE = 32          # P1 写入区在 actual / expected 里的起始槽位（前面留给指令序列的结果）


@dataclasses.dataclass
class PressureConfig:
    stores: int = 4
    addr_checks: int = 4
    compare_interval_s: float = 20.0


def p1_slot_count(cfg: PressureConfig) -> int:
    """P1 一共用到多少个槽位。"""
    return cfg.stores + 1


def _interval(cfg: PressureConfig) -> str:
    return repr(float(cfg.compare_interval_s))


def p1_code(cfg: PressureConfig, same_address: bool) -> str:
    """两组连续写入：第一组写同一个地址；第二组在 same_address 为 False 时写不同地址。
    每次写入的值都是新取的随机数，最后留在内存里的值同时记入黄金值。"""
    lines = ["{",
             f"    uint64_t *fe_p1_base = state->actual + {P1_BASE};",
             f"    uint64_t *fe_p1_gold = state->expected + {P1_BASE};"]
    for group in (0, 1):
        for index in range(cfg.stores):
            if group == 0:
                slot = "0"
            else:
                slot = "1" if same_address else f"{1 + index}"
            value = f"fe_p1_v{group}_{index}"
            lines.append(f"    uint64_t {value} = random64();")
            lines.append(f'    asm volatile("str %0, [%1]" : : "r"({value}), '
                         f'"r"(fe_p1_base + {slot}) : "memory");')
            lines.append(f"    fe_p1_gold[{slot}] = {value};")
    lines.append("}")
    return "\n".join(lines)


def p2_code(cfg: PressureConfig) -> str:
    """把算出的地址与预期的地址比对 cfg.addr_checks 次，任何一次不符都报告出错。"""
    return "\n".join(
        'if (fe_composed != fe_expected) report_fail_msg('
        '"sdc-fuzzing P2: composed address %llx != expected %llx", '
        '(unsigned long long)fe_composed, (unsigned long long)fe_expected);'
        for _ in range(cfg.addr_checks))


def p3_decl() -> str:
    return "std::chrono::steady_clock::time_point fe_last_check = std::chrono::steady_clock::now();"


def p3_tick(cfg: PressureConfig, check_call: str) -> str:
    return ("if (std::chrono::steady_clock::now() - fe_last_check >= "
            f"std::chrono::duration<double>({_interval(cfg)})) {{\n"
            "    fe_last_check = std::chrono::steady_clock::now();\n"
            f"    {check_call};\n"
            "}")


def p3_final(check_call: str) -> str:
    return f"{check_call};"
