# pjournal-esp32

ESP32-S3 上的个人日记工具，配备 4.2 寸 RLCD 黑白全反射屏，支持蓝牙键盘输入、拼音输入法、GTD 任务管理、大纲写作、多端同步等功能。

> **刷机入口**：不用装 ESP-IDF / esptool / Python —— 浏览器打开
> **<https://autumnc.github.io/pjournal-esp32/>**（Chrome / Edge 桌面版），用 Type-C 数据线连上设备即可刷。
> 细节见 [网页刷机](#网页刷机)；命令行刷法见 [烧录](#烧录)。

## 硬件需求

| 组件 | 规格 |
|------|------|
| **主控** | ESP32-S3 (PSRAM 8MB+, Flash 16MB) |
| **屏幕** | RLCD 4.2" 400×300，ST7305 驱动 (SPI) |
| **RTC** | PCF85063 (I2C)，带 CR2032 电池 |
| **SD卡** | SDMMC 1-line 模式，FAT32 格式 |
| **键盘** | 蓝牙 HID 键盘 (BLE) |
| **电池** | 单节锂电池 (3.7V)，ADC 分压检测 |
| **按键** | BOOT (GPIO0) + 用户按键 (GPIO18) |

**引脚定义**: 见 `main/user_config.h`

## 功能特性

- **自由写作** / **提示写作**：新建日记条目
- **模板日记** (`m`)：套用 SD 卡 `Templates` 目录中的 Markdown 模板，`{{date}}` / `{{weekday}}` 自动填入当天日期与星期；编辑器内 `Ctrl+W` 获取当前天气填入 `{{weather}}`（地区在「设置」→「模式设置」→「天气地区」中填写，数据源 uapis.cn，无需 Key）；模板可在「设置」→「模式设置」中选择和预览，选择「无」会关闭模板日记（主界面入口、模板预览与天气地区设置一并隐藏）；首次开机若 SD 卡上没有 `Templates` 目录，会自动写入内置的几套默认模板
- **拼音输入法**：中文输入、词库联想、用户词典（单字优先），联想态下回车/退格透传编辑器，候选高亮选择可在设置中开启，`Ctrl+Space` 中/英切换，`Shift+Space` 全角/半角，`Ctrl+Shift+F` 繁/简切换，`Ctrl+D` 删除动态用户词，左Shift单击临时英文模式
- **v 模式快捷输入**：裸 `v` 出常用文字表情（颜文字）候选；`v/编码` 按拼音/声母搜索文字表情（如 `v/kaixin`、`v/kx` 匹配开心相关的表情，支持渐进过滤，闭合 `v/kaixin/` 或任意字母编码时数字键 1-9 直选）；`v/bd` 搜中文标点；`v/t/` 时间、`v/d/` 日期、`v/w/` 星期，以 `/` 闭合后出候选（时间/日期各 3 种格式，星期为英文/中文）；方向键移动反白高亮后空格/回车确认。词库来自万象拼音颜文字词库，按 16/22pt 字形覆盖过滤后内嵌（`scripts/kaomoji_convert.py` 生成）
- **英文单词输入**：英文模式下输入字母出单词联想（内置万词词库），输入首字母大写时候选自动首字母大写；连续上屏两个单词且中间无空格时自动补空格分隔
- **词库管理**：「设置」→「词库管理」，固定/动态/联想词库的查看、搜索、多选删除、添加词条，`i/e` 按约定文件导入/导出
- **GTD 任务管理** (`t`)：分层任务、项目、标签/情境、筛选、归档、任务摘要
- **大纲写作** (`o`)：大纲式写作，支持项目、标签、标题层级、详情面板、摘要
- **灵感面板** (`Ctrl+I`)：快速记录灵感，支持关键词、内容检索、复制到剪贴板
- **剪贴板历史**：`Alt+V`/`Win+V` 在任何界面弹出浮动菜单，保存最近 10 条（单条上限 32 KB，内容与索引都在 PSRAM），`↑↓`/`j/k` 选择、`Enter` 粘贴到当前输入框、`d` 删除、`Esc` 关闭；相同内容自动去重并置顶，重启即清空。菜单里按 `w` 可临时开启网络剪贴板，用电脑浏览器打开屏幕上的地址即可查看、编辑、新增或删除条目（方便把 PC 上的文本传到设备），`Esc` 回到列表并停服
- **蓝牙键盘**：一键配对 / 开机与休眠唤醒后自动重连（60 秒内每 5 秒重试，期间按键盘任意键唤醒键盘即可接上）
- **过往日记浏览**：按日期排序、查看详情、编辑；`t` 弹出浮动日历按日期筛选（有日记的日期加粗），`/` 输入时实时筛选，Enter 再全文搜索（PSRAM 分块读取，增量扫描，搜索中按 Esc 可取消）
- **版本历史**：保存时自动生成历史快照（「设置」中开启「版本历史」），可查看、恢复、删除历史版本
- **编辑器**：Markdown 实时渲染、标题折叠（`Ctrl+T`）、打字机模式（光标始终居中 + 按键音效）、自动保存、撤销/重做、选择/复制/粘贴、查找/替换（`Ctrl+/`）、发送至 Flomo、快捷键帮助（`Ctrl+?`）
- **行号与 Vi 模式**：设置中可开启正文左侧行号；Vi 模式提供插入/普通/可视（含可视行）模式，支持 `h/j/k/l`、`w/b`、操作符 `d/c/y/>/<`、计数、命名寄存器、`f/t` 跳转、`/` `?` 搜索、`:` 命令行、`u` 撤销、`p/P` 粘贴等 vi 键位
- **编辑器快捷菜单**：单按左 `Win` 弹出浮动面板，列出快捷键与功能（保存、剪贴板、灵感、发送 Flomo、查找/替换、版本历史、AI 提示词、AI 润色、文件管理器、语音听写、帮助、退出）；菜单项按当前模式自动隐藏，`↑↓` 选择、`Enter` 执行、`Esc`/再按 `Win` 关闭
- **快捷编辑**：SD 卡根目录 0-9.txt 十个文件快速编辑，自动保存、重启续编上次文件，`Ctrl+0-9`/`Ctrl+n`/`Ctrl+p` 切换文件
- **文件编辑**：普通文本文件编辑模式，默认自动保存并在重启后继续上次文件，`Ctrl+E` 打开/关闭本地文件管理器，`a` 新建、`r` 改名、`d` 删除确认、`Enter` 打开文件
- **发送至 Flomo**：`Ctrl+F` 即时反馈面板，防止重复发送
- **AI 润色**：双击 `BOOT` 全文润色，编辑器 `Ctrl+O` 润色选中文本，支持自定义润色提示词（设置）
- **语音听写**：双击 `USER` 实时语音听写（xiaozhi STT）
- **WebDAV 同步**：上传/下载日记到远程存储，同步状态即时显示
- **AI 提示生成**：`Ctrl+P` 根据个人设置生成写作提示
- **NTP 时间同步**：支持自定义 NTP 服务器
- **网络文件管理**：通过浏览器管理 SD 卡文件（可选访问令牌保护）

## Markdown 渲染

编辑器支持 Markdown 实时语法渲染（可在「设置」中关闭 Markdown渲染）。所有标记均替换为同宽内容，光标、选中、折行保持对齐。光标置于标题行按 `Ctrl+T` 可折叠/展开该标题下的正文（折叠后标题图标保留，右侧追加折叠标志 uF09DA，标题随之后移；支持嵌套折叠，光标落入折叠区时自动展开）。

### 块级标记

| 输入 | 渲染效果 |
|------|----------|
| `#` ~ `######` 标题 | 行首标记替换为标题符号，内容加粗 + 下划线 |
| `- ` / `* ` / `+ ` 无序列表 | `• ` 圆点 |
| `1. ` / `1)` / `1、` 有序列表 | 序号加粗，整体右移 1 格 |
| `一、` / `二、` / `十、` 中文序号 | 中文序号加顿号加粗，整体右移 1 格 |
| `- [ ]` / `- [x]` 任务 | `☐` / `✓` |
| `> ` 引用 | 左侧竖线 + 内容缩进 |
| `---` / `***` / `___`（≥3 个） | 水平分割线 |
| ```` ``` ```` 代码围栏 | 围栏行画横线，围栏内内容反白 |

### 行内标记

| 输入 | 渲染效果 |
|------|----------|
| `**加粗**` / `***加粗+下划线***` | 加粗 / 加粗 + 下划线 |
| `*斜体*` | 下划线 |
| `` `代码` `` | 反白 |
| `[链接](https://…)` | 反白 + 下划线 |
| `~~删除~~` | 删除线 |
| `==高亮==` | 着重号 |
| `\*` | 转义，显示原文 |

列表行在行尾回车自动续行：下一行带同款标记；有序列表序号自动递增（`1.`→`2.`、`一、`→`二、`）。空列表项回车结束列表。

## 快捷键

### 主界面

| 快捷键 | 功能 |
|--------|------|
| `p` | 提示写作 |
| `f` | 自由写作 |
| `m` | 模板日记 |
| `v` | 查看过往日记 |
| `t` | GTD 任务管理 |
| `o` | 大纲写作 |
| `w` | WebDAV 同步 |
| `n` | Flomo 笔记 |
| `s` | 设置 |
| `?` | 使用说明 |
| `Ctrl+I` | 灵感面板（全局） |

### 编辑器

| 快捷键 | 功能 |
|--------|------|
| `Ctrl+Space` | 中/英输入法切换 |
| `Ctrl+D` | 删除动态用户词（输入编码后选择要删除的词） |
| `Shift+Space` | 全角/半角切换 |
| `Ctrl+Shift+F` | 繁/简切换 |
| `左Shift 单击` | 临时英文模式切换 |
| `Ctrl+S` | 保存 |
| `Ctrl+Q` | 退出编辑 |
| `Ctrl+Z` | 撤销 |
| `Ctrl+R` / `Ctrl+Shift+Z` | 重做（查找/替换对话框打开时 `Ctrl+R` 为替换当前匹配） |
| `Ctrl+Y` | 查看当前日记历史版本 |
| `Ctrl+P` | AI 生成写作提示 |
| `Ctrl+F` | 发送正文到 Flomo |
| `Ctrl+C/X/V` | 复制 / 剪切 / 粘贴 |
| `Alt+V`/`Win+V` | 剪贴板历史菜单（全局可用，`Enter` 粘贴到当前输入框） |
| `Ctrl+A` | 全选 |
| `Shift+方向键` | 选择文本 |
| `Home` / `End` | 行首 / 行尾 |
| `PageUp` / `PageDown` | 上一屏 / 下一屏 |
| `Ctrl+/` | 打开查找/替换对话框 |
| `Ctrl+?` | 打开快捷键帮助对话框 |
| 单按左 `Win` | 打开浮动快捷菜单（列出快捷键与功能，`↑↓` 选择、`Enter` 执行、`Esc` 关闭）；「AI 润色」有选区时润色选区，否则润色全文 |
| `Alt+O` | 打开大纲目录（TOC）浮层，`Enter` 跳到对应标题 |
| `Ctrl+M` | 开关 Markdown 实时渲染 |
| `Ctrl+O` | AI 润色选中文本 |
| `Ctrl+W` | 获取当前天气填入 `{{weather}}`（仅模板日记） |
| `Ctrl+T` | 折叠/展开当前 Markdown 标题下的正文 |
| 双击 `BOOT` | AI 全文润色 |
| 双击 `USER` | 语音听写 |

> 快捷菜单按当前模式隐藏不可用项：版本历史（未开启时）、AI 提示词（非提示写作）、文件管理器（非文件编辑）；「AI 润色」有选区时润色选区，否则润色全文。设置中字母选字键为左 `Win` 且候选条可选字时，`Win` 单击优先给输入法选字，不弹菜单。
>
> 键盘需把左 `Win` 配置为 layer-tap（短按发 LGUI、长按切层），固件才能收到「单按 Win」事件。

### 历史版本（编辑器 `Ctrl+Y`，日记列表/详情 `h`）

| 快捷键 | 功能 |
|--------|------|
| `j` / `k` | 上移 / 下移 |
| `Enter` | 预览所选历史版本 |
| `r` | 恢复所选历史版本（确认后 `Enter`） |
| `d` | 删除所选历史版本（确认后 `Enter`） |
| `q` / `Esc` | 返回 |

> 预览时可 `j`/`k`、`PageUp`/`PageDown` 滚动，`r`/`d` 同样可用；`Esc` 返回列表。

### 查找/替换对话框（`Ctrl+/`）

| 快捷键 | 功能 |
|--------|------|
| `Enter` | 下一处匹配 |
| `Ctrl+Enter` | 上一处匹配 |
| `Tab` | 切换 查找/替换 字段 |
| `Ctrl+R` | 替换当前匹配 |
| `Ctrl+A` | 全部替换 |
| `Esc` | 关闭对话框 |

### 快捷键帮助对话框（`Ctrl+?`）

| 快捷键 | 功能 |
|--------|------|
| `↑` / `↓` | 上 / 下滚动 |
| `PageUp` / `PageDown` | 上一屏 / 下一屏 |
| `Esc` 或 `Ctrl+?` | 关闭对话框 |

### 快捷编辑（快捷编辑模式）

| 快捷键 | 功能 |
|--------|------|
| `Ctrl+0` ~ `Ctrl+9` | 直接切换到对应文件 (0.txt-9.txt) |
| `Ctrl+n` / `Ctrl+p` | 下一个 / 上一个文件 |
| `Esc` / `Ctrl+Q` | 保存并跳转到设置 |

> 个人日记模式下 `Ctrl+P` 为 AI 生成写作提示；快捷编辑模式下切换上一个文件。

### 文件编辑模式

| 快捷键 | 功能 |
|---|---|
| `Ctrl+E` | 打开/关闭本地文件管理器 |
| `a` | 新建文件 |
| `r` | 改名 |
| `d` | 删除，需 `Enter` 确认 |
| `Enter` | 打开选中文件/进入目录 |
| `Esc` / `Ctrl+Q` | 保存并跳转到设置 |

### 通用

| 快捷键 | 功能 |
|--------|------|
| `ESC` | 返回上一级面板 |
| `j` / `k` | 上移 / 下移 |
| `h` / `l` | 左移 / 右移 |
| `Enter` | 确认 / 进入详情 |
| `d` | 删除条目 |
| `e` | 编辑当前条目 |
| `?` | 帮助 |

### GTD 任务管理

| 快捷键 | 功能 |
|--------|------|
| `j` / `k` | 上移 / 下移任务 |
| `h` / `l` | 提高 / 降低层级 |
| `z` / `Z` | 折叠 / 全部折叠展开 |
| `a` | 添加任务 |
| `i` | 添加子任务 |
| `r` | 重命名 |
| `Enter` | 任务详情（编辑字段、优先级、截止日期） |
| `Space` | 切换完成状态 |
| `Shift+↑` / `Shift+↓` | 连续多选 |
| `d` | 删除任务（多选时批量删除） |
| `Tab` | 切换标签 |
| `/` | 筛选 |
| `A` | 归档管理 |
| `s` | 任务摘要 |
| `c` | 情境管理 |
| `t` | 标签管理 |
| `n` | 新建项目 |

### 大纲写作

| 快捷键 | 功能 |
|--------|------|
| `a` / `i` | 添加标题 / 子标题 |
| `r` | 重命名 |
| `Enter` | 详情面板 |
| `f` | 关联文件 |
| `s` | 摘要 |
| `d` | 删除标题 |
| `Tab` | 切换项目 |
| `/` | 筛选 |
| `t` | 标签管理 |
| `j` / `k` | 上移 / 下移 |
| `h` / `l` | 提高 / 降低层级 |

### 灵感面板

| 快捷键 | 功能 |
|--------|------|
| `a` | 添加灵感 |
| `d` | 删除灵感 |
| `Enter` | 编辑内容 |
| `k` | 编辑关键词 |
| `/` | 检索灵感（内容 / 关键词） |
| `c` | 复制到剪贴板 |
| `q` / `Esc` | 返回 |

### 物理按键

| 按键 | 单击 | 双击 | 长按 |
|------|------|------|------|
| **用户按键 (GPIO18)** | 蓝牙管理/GTD列表: `↑` | 蓝牙管理: 添加(管理模式)/返回(扫描模式); GTD列表: 平铺/项目树切换任务状态, 项目列表进入选中项目 | 蓝牙管理: 连接选中设备; GTD列表: 切换标签; 其他: 进入蓝牙管理 |
| **BOOT (GPIO0)** | 蓝牙管理/GTD列表: `↓` | 蓝牙管理: 删除(管理模式)/返回(扫描模式); GTD项目树: 返回项目选择菜单 | 蓝牙管理: 返回; 其他: 进入休眠(任意按键唤醒) |

> 休眠:长按 BOOT 进入(单击不再休眠),休眠中按任意物理按键唤醒,唤醒后立即恢复休眠前画面。

## 编译

### 环境要求

- ESP-IDF **5.5**
- Python 3.14+
- 目标芯片: ESP32-S3

### 编译步骤

```bash
# 加载 ESP-IDF 环境
. /path/to/esp-idf/export.sh

# 编译
idf.py build

# 生成合并固件（bootloader + partition + app）
esptool.py --chip esp32s3 merge_bin -o build/pjournal-merged.bin \
  --flash_mode dio --flash_size 16MB --flash_freq 80m \
  0x0 build/bootloader/bootloader.bin \
  0x8000 build/partition_table/partition-table.bin \
  0x10000 build/pjournal.bin
```

### 开发检查与发布

```bash
# 输入法回归检查
python3 scripts/check_ime_all.py

# 万象/Rime 资源导入预览: 生成 seg/predict/symbol 三个 delta,默认不改固件资源
python3 scripts/wanxiang_ime_import.py /path/to/wanxiang.dict.yaml

# 审核 delta 后再合并,随后重新生成派生表
python3 scripts/wanxiang_ime_import.py /path/to/wanxiang.dict.yaml --apply
python3 scripts/generate_seg_table.py
python3 scripts/add_ime_predictions.py
python3 scripts/kaomoji_convert.py

# 发布辅助：更新版本、跑 IME 检查、构建并生成 merged 固件
python3 scripts/release.py X.Y.Z --build-dir build-ime
```

发布脚本默认只生成本地产物；加 `--commit --push --github-release` 后才会提交、推送 tag 并创建 GitHub Release。

### IME 性能基准

输入法延迟基准使用单独的 perflog 构建；正常固件中 `PJOURNAL_IME_PERF_LOG` 为关闭状态，相关计时代码与日志不会进入运行热路径。

```bash
# 加载 ESP-IDF 环境
. /home/ywz/esp-idf/export.sh

# 构建带 IME perflog 的固件
idf.py -B build-ime-perflog -DPJOURNAL_IME_PERF_LOG=ON build

# 烧录并保存 monitor 日志
idf.py -B build-ime-perflog -p /dev/ttyUSB0 flash monitor | tee ime-perf.log

# 汇总每个输入码的 avg / p95 / max
python3 scripts/ime_perf_report.py ime-perf.log
```

建议每次按固定输入序列录制，如 `shuru`、`shurufa`、`sr`、`srf`、`womenxianzaiqu`、`jintiantianqihenhao`；对比优化前后时保持同一词库、同一设置、同一输入顺序。

### 烧录

这块板子的 USB 是芯片内置的 USB-Serial-JTAG，枚举成 `/dev/ttyACM0`（以 `ls /dev/tty*` 实际结果为准）。

```bash
# 合并固件一步烧录
esptool.py --chip esp32s3 -p /dev/ttyACM0 -b 460800 \
  --before default_reset --after hard_reset \
  write_flash 0x0 pjournal-4.9.5-merged.bin

# 或分步烧录
idf.py -p /dev/ttyACM0 flash
```

### 网页刷机

`webflasher/` 是一个纯静态的网页刷机台：浏览器里用 WebSerial + esptool-js 把整包写到 `0x0`，
用户不用装 ESP-IDF、esptool 或 Python（需要 Chrome / Edge 桌面版，WebSerial 只有它们有）。
站点发到 `gh-pages` 分支，用 GitHub Pages 提供：

- 线上地址：<https://autumnc.github.io/pjournal-esp32/>
- 站点源码：`webflasher/`（`index.html` + `flasher.js` + `style.css` + `vendor/esptool-js.bundle.js`）。
  它与 `pjournal-pico` 的刷机台同源，踩过的坑写在 `flasher.js` 文件头，改之前先读那段。
- 固件不进版本库：发布时把整包拷进站点的 `firmware/` 并生成 `firmware.json`（含 sha256 / md5），
  页面只读**同源**的 `./firmware.json` 与 `./firmware/*.bin`（GitHub Release 资产不发 CORS 头，
  浏览器读不到，所以不能直接从 Release 拉）。

发版流程里它在最后一步：

```bash
# 抬版本 → 跑检查 → 编译 → 合整包 → 本地留档
python3 scripts/release.py 4.9.6

# 提交 / 打 tag / 推远端 / 传 Release 资产
python3 scripts/release.py 4.9.6 --commit --push --github-release

# 发布网页刷机台（也可用 --publish-flasher 一步接在上一条后面）
scripts/publish_flasher.sh --tag v4.9.6 --bin pjournal-4.9.6-merged.bin

# 不想推远端，只落盘本地预览（改页面时用这个）
scripts/publish_flasher.sh --bin pjournal-4.9.6-merged.bin --out /tmp/site
cd /tmp/site && python3 -m http.server 8777   # Chrome 打开 http://localhost:8777/
```

脚本会先自检整包（长度 + `0x0`/`0x8000`/`0x10000` 三处魔数），挡下「把 app-only 的
`pjournal-<版本>.bin` 当整包发上去」这种会砖的误操作；发布走临时目录里 `git init` + force-push，
**不碰主工作区的 git 状态**。首次发布需要开一次 Pages：

```bash
gh api -X POST repos/autumnc/pjournal-esp32/pages \
  -f source[branch]=gh-pages -f source[path]=/
```

## SD 卡目录结构

```
/sdcard/
├── 0.txt ~ 9.txt       # 快捷编辑文件（快捷编辑模式）
├── .quick_history/     # 快捷编辑历史快照（开启版本历史后生成）
├── pjournal/          # 日记
│   ├── entries/       # 日记文件 (YYYY-MM-DD_HHMMSS.txt)
│   ├── .history/      # 日记历史快照（每篇一个子目录，保留最近 10 个）
│   ├── settings.json  # 设置
│   └── bt_paired.dat  # 蓝牙配对信息
├── gtd/               # GTD 任务管理
│   ├── gtd.json       # 任务数据
│   └── gtd_export_*.md  # 任务导出
└── outline/           # 大纲写作 + 灵感面板
    ├── *.json         # 大纲项目
    └── inspiration.json  # 灵感数据
```

## 设置项

| 设置 | 说明 |
|------|------|
| 工作模式 | 个人日记 / 快捷编辑（切换重启生效） |
| 主页视图 | 周视图 / 月视图（月视图以 22pt 日历显示当月，今日细框高亮） |
| 文字方向 | 横排 / 竖排，控制日记编辑、查看与历史预览的正文排版 |
| 竖排参考线 | 开 / 关，竖排模式下显示；开启后可选实线、虚线、点状虚线 |
| 输入模式 | 正常 / 打字机（打字机:编辑光标始终居中,不足留白;可单独开关打字音） |
| 夜间模式 | 开 / 关，全局反色为黑底白字（整帧发送前反转缓冲，切换即时生效） |
| 打字音效 | 开 / 关（仅打字机模式下显示；关闭后不播放按键音） |
| 中文音效触发 | 按键触发(每键一声) / 上屏触发按字数 / 上屏触发单声（仅打字机模式且打字音开启时显示） |
| 打字音效音量 | 0-100 分档,0 静音（仅打字机模式且打字音开启时显示） |
| 打字音效音色 | 18 种机械/静电容轴体采样（MX 黑/青/茶/红轴、奶油轴、圣熊猫、EG水晶紫、绿松石、静电容紫等，各分 ABS/PBT 键帽与全行程）（仅打字机模式且打字音开启时显示） |
| 词库管理 | 固定/动态/联想词库管理：查看、搜索、多选删除、添加词条，`i/e` 导入/导出 |

词库管理导入/导出文件位于 `/sdcard/settings/`：动态词库 `userdict_import.txt` / `userdict_export.txt`，固定词库 `userdict_fixed_import.txt` / `userdict_fixed_export.txt`，联想词库 `userpredict_import.txt` / `userpredict_export.txt`。
| Deepseek Key | AI 提示生成 API Key |
| Flomo 邮箱/密码 | Flomo API 登录凭证 |
| 生成 Flomo Token | 由邮箱/密码生成 API Token |
| WebDAV URL/用户/密码 | 远程同步地址 |
| 个人经历/爱好 | AI 提示上下文 |
| WiFi 扫描连接 | 扫描附近 WiFi，选中网络后输入密码（写入 WiFi SSID/密码） |
| WiFi SSID/密码 | 网络连接 |
| 时区 | 如 `CST-8` |
| NTP 服务器 | 如 `pool.ntp.org` |
| 自动保存 | 开启后 3 秒无操作自动存储 |
| 恢复草稿 | 开启后编辑中断电/崩溃可恢复未保存内容（默认开启，关闭后不再写入与提示） |
| 版本历史 | 开启后保存时自动生成历史快照（默认关闭） |
| 自动休眠 | 开启后键盘/按键空闲 10 分钟进入 light sleep 休眠，物理按键唤醒 |
| 休眠保留画面 | 开启后休眠期间保留最后画面；关闭则白屏最省电 |
| 字体大小 | 候选字与正文显示字号 |
| 网络同步时间 | 联网后同步 RTC 时间 |
| Markdown渲染 | 开启编辑器 Markdown 实时语法渲染 |
| 首行缩进 | 开启后普通段落首行缩进 2 个中文字符 |
| 行距 | 正文行距：紧凑 / 标准 / 宽松 / 超宽（默认标准） |
| 显示行号 | 开启后在正文左侧显示绝对行号（默认关闭） |
| Vi 模式 | 开启后编辑器使用 vi 键位（插入/普通/可视模式，默认关闭） |
| 润色提示词 | AI 润色的自定义指令（多行，替换内置默认润色原则） |
| 文件管理密码 | Web 文件管理的可选访问令牌，请求需 `X-Auth-Token` 头或 `?token` 参数 |

## 导航层级

```
主界面
├── 编辑器（自由写作 / 提示写作 / Ctrl+P）
│   ├── ESC → 主界面 / 过往列表 / 详情
│   └── Ctrl+Y → 历史版本（当前日记）
├── 过往日记列表
│   ├── Enter → 详情
│   │   ├── e → 编辑器 → ESC → 详情
│   │   └── h → 历史版本
│   ├── e → 编辑器 → ESC → 列表
│   └── h → 历史版本
├── 历史版本（Enter 预览 / r 恢复 / d 删除 / q 返回）
├── GTD 任务管理 (t)
├── 大纲写作 (o)
├── 灵感面板 (Ctrl+I)
├── 设置
│   └── Web 文件管理（浏览器访问 SD 卡）
├── WebDAV 同步
├── 蓝牙管理（长按用户按键）
└── Flomo 发送
```

快捷编辑模式（设置中切换，重启生效）:开机直接进入编辑器编辑 0.txt-9.txt，`Esc` 跳转设置，再按 `Esc` 返回快捷编辑。

## 版本

当前版本: v5.0.7

## License

MIT
