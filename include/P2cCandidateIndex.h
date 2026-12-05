#pragma once

namespace weasel {

// 生成候选不属于 librime；其余候选保留原有相对顺序。
constexpr int P2cLibrimeIndex(int visual, int generated) {
  return visual == generated ? -1 : visual - (visual > generated ? 1 : 0);
}

// 计算 ✦ 生成候选的 0-based 插入索引：
// configured_position > 0 时按 1-based 显式位次（裁剪到 [0, candidate_count]）；
// 否则兼容旧配置 prefer_generated / learned_count >= 2（默认第 2 位，即索引 1）。
constexpr int P2cGeneratedIndex(int configured_position,
                                bool prefer_generated,
                                int learned_count,
                                int candidate_count) {
  int idx = configured_position > 0
                ? (configured_position - 1)
                : ((prefer_generated || learned_count >= 2) ? 0 : 1);
  if (idx < 0)
    idx = 0;
  if (idx > candidate_count)
    idx = candidate_count;
  return idx;
}

}  // namespace weasel
