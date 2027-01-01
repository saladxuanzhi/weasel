# 前词搭配学习配置包

适用于当前使用的 rime_ice 全拼方案，不包含个人词库或历史记录。

1. 将 `lua/contextual_pair.lua` 放进 Rime 用户目录的 `lua/`。
   必须与 custom 配置一起使用；只复制 YAML 会引用尚未安装的 Lua 组件。旧版脚本有候选迭代接口错误，需要替换为本目录最新版。
2. 将 `rime_ice.custom.yaml` 中的 patch 合并进自己的同名文件，已有设置需保留。
3. 将 `weasel.custom.example.yaml` 中的 patch 合并进自己的 `weasel.custom.yaml`。
4. 如果原先有万象 gram，删除源方案中的 grammar 段，将 translator/contextual_suggestions 设为 false，再移除不再使用的 gram 文件。
5. Windows 托盘右键“重新部署”，再重启小狼毫服务。

混输需使用同一版本的服务端、TSF 和推理 DLL。在中文模式下试打 `woyongpython`。右键“混输策略”直接更新用户目录 `weasel.custom.yaml` 中的 `mixed_input/mode`，可选 `chinese_first`、`balanced` 或 `english_first`。切换后下一次输入生效。[配置说明](../../README.md#中英文混输)

独立表情面板可从托盘打开。将 `emoji_panel/hotkey` 设为 `"Control+Shift+E"` 可启用快捷键，留空或省略则关闭快捷键。若原方案仍有内联表情，请在 `rime_ice.schema.yaml` 移除 `simplifier@emoji` 滤镜及对应的 emoji 开关。仅修改 reset 不能阻止旧状态恢复。更新雾凇后需复查这两处。错拼纠正依赖匹配版本的推理 DLL 和通变模型。

本仓库不提供模型权重下载。请到 [青简项目](https://github.com/qingjian-team/qingjian) 查阅获取方式。
模型仍需放入安装目录或用户目录。文件名为 hanzhang-tongbian-small.qjm。
原生 DLL 已随安装包提供。安装器会将匹配架构的 weasel_p2c.dll 放到服务端同目录。无需单独下载。

新版 Weasel 默认保留词库第一项，将生成句放在第二项，避免停键后改变默认提交的词句。`weasel.custom.yaml` 的 patch 下可设置 `p2c/prefer_generated: false`；改为 true 则恢复生成优先。这个开关需要安装支持它的新构建，修改后重启服务。

生成项默认显示为 `✦ 生成的句子`，标记不进入提交文本。可在 `weasel.custom.yaml` 的 patch 中设置：

```yaml
  p2c/marker: "✦"
  p2c/marker_position: prefix
  p2c/show_source: false
```

marker 可换成 `✧`、`★` 或自定义文字。marker_position 可选 prefix（候选前）、comment（候选注释中）、none（不显示）；marker 设为空字符串也可关闭。comment 模式需主题允许显示注释。星标只表示额外生成项；与 Rime 同文而去重的结果，仍通过 show_source 的“通变同文”诊断标记辨认。本轮没有实现单独给生成项染色。

模型提供生成对数概率分数，但与 librime quality 不在同一尺度，也不是语义正确率。目前不据此自动抢占首位，默认继续放第二项。

排查候选质量时，可设置 `p2c/show_source: true` 并重启服务：`〔Rime〕` 表示 librime 候选流（含 Lua 排序），`〔通变生成〕` 表示额外插入的模型生成项；`〔Rime〕〔通变同文〕` 表示模型首选与该 Rime 候选相同，已去重并保留原排名。仅凭第一、第二的位置不能判断来源。若要复现旧版“生成优先”策略，可同时设 `p2c/prefer_generated: true`；检查后自行选择策略，来源标记可关闭。

手动选定前半句后，模型只处理剩余的未选拼音，选生成项时保留已确认前缀。`min_keys` 按剩余字母数判断，例如前半句已选、只剩 cha 时不调用整句模型。光标在中间，或预编辑格式无法与原始拼音对齐时，保留普通候选；不会退回猜测完整原始输入。

开关和限制见 CONTEXTUAL-PAIR.md。关闭 contextual_pair/enabled 后恢复原排序。此功能学习已选择的中文搭配，不提供未学习过的神经语义判断。

`lua/tests/` 仅供开发验证，日常使用无需复制。
