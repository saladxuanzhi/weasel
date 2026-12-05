本版本基于 Rime Weasel，在青简「含章·通变」本地整句生成的基础上，新增「章句」与「致一」本地上下文重排，并强化搭配学习与升级体验。

### 新增功能
- **章句·词级三元重排（Trigram）**：支持 `zhangju-full.qjm` / `zhangju-lite.qjm` 本地词级上下文重排（`trigram/enabled`、`trigram/weight`，找不到模型时自动关闭）。
- **致一·上下文融合重排（Zhiyi）**：支持本地 `zhiyi` 模型目录上下文候选重排（`zhiyi/enabled`、`zhiyi/weight`，找不到模型时自动关闭）。
- **TSF 光标前文（Surrounding Text）感知**：TSF 前端读取光标前最多 64 字上文供重排模型使用，并自动跳过密码与隐私输入框。
- **托盘与 TSF 语言栏快捷开关**：新增「开启/关闭重排模型 (&M)」菜单项（支持简中/繁中/英文）。
- **P2C 生成候选位次与选词记忆**：新增 `p2c/position`（1-based）自定义 `✦` 候选显示位次；新增 `P2cChoiceMemory` 记忆用户手动选中的 `✦` 生成候选并持久化。
- **前词搭配学习（`contextual_pair.lua`）升级**：区分句中/句末标点边界、支持组词已确认前缀感知、长前文后缀回退加权、近期手动纠错加权、`✦` 上屏交接，以及 3 列聚合 TSV 持久化与容量淘汰（`max_entries` / `compact_interval`，兼容旧版 2 列数据自动迁移）。

### 重要修复与改进
- **重排过滤与分段选词接管**：跳过英文/大写/数字/符号输入；整句输入强制纯中文且完整覆盖音节；分段选词（`sel_start > 0`）时由重排模型完整接管所有纯中文候选（三元分按字数归一化）。
- **回车键交还 Rime**：不再拦截 `Return` / `KP_Enter`，保留 Rime 原生回车上屏行为。
- **修复 Q8 共享词表嵌入**：修复 `weasel-neural` 中 Q8 量化字符语言模型的共享 embedding 处理。
- **修复升级覆盖被占用 DLL**：安装器新增 `RenameIfLocked`，升级时若 TSF DLL（`weasel.dll` / `weaselx64.dll` / `weaselARM*.dll`）被宿主进程占用则先改名并标记重启后清理，避免静默跳过覆盖。

### 下载与安装
下载 `weasel-*-installer.exe` 安装。
可选配置与 Lua 文件位于 `p2c-rime-config.zip`。
校验值见 `SHA256SUMS.txt`。

升级后，请重新部署并重启服务（如升级时有 DLL 被占用，按提示重启系统生效）。
配置说明见[仓库 README](https://github.com/saladxuanzhi/weasel#readme)。

本仓库不提供青简模型权重，也不提供权重下载直链。
模型说明与获取方式请查阅 [qingjian / 青简项目](https://github.com/qingjian-team/qingjian)。
