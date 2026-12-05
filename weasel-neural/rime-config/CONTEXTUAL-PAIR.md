# 前词搭配学习

适用于当前 `rime_ice` 全拼方案。修改 `rime_ice.custom.yaml` 后，在 Windows 托盘执行“重新部署”：

```yaml
patch:
  contextual_pair/enabled: true
  contextual_pair/timeout_seconds: 60
  contextual_pair/candidate_limit: 24
  contextual_pair/max_entries: 20000
  engine/filters/@before 4: lua_filter@*contextual_pair
```

可配置项：

- `contextual_pair/enabled`：布尔开关；改为 `false` 并重新部署后不读取也不记录搭配，恢复原始候选顺序。
- `contextual_pair/timeout_seconds`：上下文超时秒数，默认 `60`。
- `contextual_pair/candidate_limit`：参与重排的候选数量上限，默认 `24`（限制范围 `1..64`）。
- `contextual_pair/max_entries`：词对表最大条数上限，默认 `20000`（限制范围 `100..200000`）。
- `contextual_pair/compact_interval`：增量追加多少次后自动合并压缩 TSV，默认 `64`（限制范围 `1..10000`）。

## 学习与排序机制

1. **前词搭配与标点边界**：以上一次完整上屏的中文片段（最长 32 字）作为前文。若上屏句中标点（`、`、`；`、`：`、`，`、`,`、`;`、`:`），保留 `env.previous` 与 `env.last_commit`，支持跨小句继续衔接搭配；若上屏句末标点（`。`、`！`、`？`、`.`、`!`、`?`）或非中文内容，则清空前文。
2. **组词前缀感知**：在多段连续输入中，若当前尚未整体上屏，但 `preedit` 中已有已确认前缀（`sel_start > 0`），会提取前缀末尾（去除尾部句中标点后）的中文片段作为本次查询的临时上下文，而不覆盖 `env.previous`。
3. **长上下文后缀回退**：对于长度超过 2 字的前文，学习时会同时记录完整前文 `(prev, text)` 与末尾 2 字后缀 `(tail2, text)`。评分时按 `精确匹配次数 * 4` 加上最长匹配后缀（按 `4→3→2→1` 字依次查找，权重分别为 `{3.0, 2.0, 1.5, 0.5}`）计分，保证精确上下文始终优先于泛化后缀。
4. **近期手动纠错加权**：在内存中为当前编码维护最多 6 条的环形纠错缓冲。当用户未选择首选且实际选用了长度不超过 4 字的中文词时记录一次纠错；同一编码下累计被手动选用 `r >= 2` 次的候选会获得 `r * 2.5` 的加权提升（同分保持原候选顺序）。
5. **P2C 优先信号与上屏交接**：当首选被搭配或纠错逻辑提升到第 1 位时，会写入 `contextual_pair_preferred` 属性供 Weasel 尊重首选；同时通过读取 `p2c_last_commit_seq` 与 `p2c_last_commit` 属性，在 `M.func` 与 `commit_notifier` 中接收 `✦` P2C 生成结果的上屏文本并纳入搭配上下文。

## 持久化与容量控制

搭配保存在用户目录 `contextual_pair.tsv`，采用聚合 3 列格式 `before\ttext\tcount`（启动时自动兼容并迁移旧版 2 列 `before\ttext` 数据与重复键）。运行期间按行追加 `before\ttext\t1`，达到 `compact_interval` 或引擎退出（`fini`）时原子合并压缩为有序 3 列 TSV。当总条目数超过 `max_entries` 时，对所有计数执行减半（`math.floor(v / 2)`）并剔除归零条目，随后立即压缩，防止文件无限膨胀。

只调整已有、覆盖相同输入范围的中文候选，不创造新词，也不会把短词提到整句前面；显式置顶规则仍然优先。停止输入法后删除 `contextual_pair.tsv` 可清除已学搭配。`rime_ice.schema.yaml` 已关闭 `contextual_suggestions`，新增 Lua 的部署产物由 Windows 重新部署生成。

## 验证

```sh
test_dir=$(mktemp -d)
lua weasel/weasel-neural/rime-config/lua/tests/contextual_pair_test.lua "$test_dir"
rm -r "$test_dir"
python3 weasel/test/TestP2cEngine/run_portable.py
```

Lua 测试覆盖 3 列 TSV 持久化与旧格式迁移、`max_entries` 减半淘汰、句中/句末标点上下文边界、已确认前缀感知、长前文后缀回退、近期手动纠错加权、`✦` P2C 上屏交接、开关、超时与特殊候选位置保留。C++ 测试使用生产 P2cEngine 线程代码和模拟 DLL 接口，不验证真实 Windows DLL、TSF 或微信窗口位置。
