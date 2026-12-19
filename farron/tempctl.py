"""farron 温度控制器：滑动窗口 + 自适应边界 + 降载决策。
规格（用户 2026-10-25）：
① 边界自适应：窗口内超过一半的温度记录已高于当前边界 → 说明应用正常工作温度本就偏高，
   提高边界（取窗口最大值），避免频繁降载；
② 触发降载：只有最新温度（window.tail()）超过当前边界时才启动降载，直到温度回落至边界以下。
自适应先于触发判定（热浸没场景先抬边界再判尾部）。
"""
from collections import deque
from dataclasses import dataclass


@dataclass
class TempDecision:
    derating: bool        # 是否处于降载（应暂停测试负载）
    boundary: float       # 更新后的温度边界（°C）
    tail: float           # 最新温度
    window_len: int
    adapted: bool         # 本次是否上调了边界


class TempController:
    def __init__(self, window_size: int = 36, boundary: float = 70.0):
        self.window = deque(maxlen=window_size)
        self.boundary = float(boundary)

    def update(self, temp: float) -> TempDecision:
        temp = float(temp)
        self.window.append(temp)
        adapted = False
        # ① 边界自适应：严格多数高于当前边界 → 抬到窗口最大值
        above = sum(1 for t in self.window if t > self.boundary)
        if above * 2 > len(self.window):
            new_b = max(self.window)
            if new_b > self.boundary:
                self.boundary = new_b
                adapted = True
        # ② 触发降载：仅最新温度超界；回落至边界以下自动解除
        derating = self.window[-1] > self.boundary
        return TempDecision(derating, self.boundary, self.window[-1], len(self.window), adapted)
