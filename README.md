# PIME 拼音 · Windows TSF 输入法

Windows 平台的拼音输入法：输入法内核直接复用 `pime-core`（WAMR 运行插件链），
界面部分不引入任何 UI 框架，全部用原生 Win32 + Direct2D 绘制。

- TSF 文本服务（`ITfTextInputProcessorEx`）：应用内直接合成、提交；翻页与选词
  由引擎决定，宿主只执行回传的命令。
- 输入方案以「方案包」分发：一个目录里带 `scheme.yaml`、链文件和它引用的
  插件副本。Windows 默认只装「拼音」和「英文」两个包；双拼（小鹤 / 自然码 /
  微软 / 搜狗）、五笔 86、仓颉作为可选包留在仓库里，按需构建后导入。方案
  由插件链（`keymap` / `parse` / `translate` / `rank` / `format`）拼装。
- 候选条 / 模式气泡：单窗口分层窗口（`WS_EX_LAYERED` + `UpdateLayeredWindow`），
  Direct2D + DirectWrite 绘制，支持高 DPI、浅色/深色、悬停、鼠标点选；
  候选条可横排或竖排，字号分小 / 中 / 大三档；每页的候选个数按这一行的
  大致总长度切分（九个二字词为准），不是固定几个；至少 4 个，且不超过
  数字键能选的个数。
- Shift 轻按切换中英文并弹出 `中` / `英` 气泡；PageUp/PageDown、上下键、
  `-` / `=`（含数字键盘）翻页，上下键等同；左右键逐个移动选中项，走到
  页尾自动翻页；空格上屏选中项；数字键、鼠标也可选词。
- 设置窗口：左侧「常规 / 外观 / 方案包 / 词库 / 关于」导航。常规页完全由
  方案包里的插件声明驱动——每页候选数、标点风格、启动默认中英文等条目都来自
  插件的 `settings`（`label` / `description` / `scope: general` / `order` /
  `value_labels`），窗口只负责画开关、滑杆和分段控件；外观页可调候选排列、
  字号与主题；「方案包」页可切换方案、逐个开关插件、微调参数、导入外部方案
  包，或「还原」掉自己的改动。界面同样不依赖 UI 框架，用 Direct2D +
  DirectWrite 自绘（卡片、分段控件、下拉菜单、开关、主题预览），支持键盘
  Tab / Enter / Esc 操作。
- 中英文状态按应用分别记忆（`HKCU\Software\PIME\AppMode`），新应用默认使用
  插件 `pime-app-mode` 声明的 `default_mode`。
- 任务栏输入指示器显示当前状态的 `中` / `英` 图标（蓝色 / 灰色）；点击图标、
  轻按 Shift 或 Ctrl+Space 都能切换，图标随状态即时刷新。
- 组合文本带蓝色点状下划线；中文标点由方案包里的 `pime-punctuation-zh` 插件
  决定，默认「智能」：按光标前后的文字判断全角还是半角（中文邻字用全角、
  英文邻字用半角），覆盖
  `，。？！；：、《》（）【】｛｝～＠＃￥％＾＆＊－＿＋＝｜／｀`，双引号 / 单引号
  自动交替成对（`“”`、`‘’`）；URL、邮箱、路径、IP、日期、版本、十六进制和
  代码表达式**内部**的标点保持半角（含中文域名 `百度.com`、数字域名
  `163.com` 和 `?a=1&b=2` 这类查询串），网址之后的句读按网址前的正文判断
  （中文正文用全角，`See example.com,` 仍是半角），纯数字后的句读（如
  `100。`）仍按上下文预测；设置里可固定为全角或半角；输入中按标点会先上屏
  候选词再输入标点（`.` 例外，见下）；宿主只负责把标点键和光标上下文转发给
  插件，插件不改写时按原始 ASCII 上屏。中文模式下未选词的拼音缓冲后按 `.`
  （或 `http(s)://` 等协议头后按 `:`）即进入网址：网址留在候选条里（标「网址」）
  直到空格 / 回车 / 方向键等提交时一次性原样上屏，Esc 放弃，不必先切英文模式。
  `v` 开头的表达式保留 ASCII 运算符，组合中的 `'` 仍作为拼音分隔符
  （`xi'an`）。候选条显示时 `-` / `=` 用于翻页，不再转成全角 `－` / `＝`。
- 剪贴板历史（Win+V）：宿主监听系统剪贴板并把内容交给方案链，插件
  `pime-clipboard` 保存有序历史；文本、HTML/RTF 富文本、图片、文件列表都
  进入历史。宿主把图片/富文本/大文本写入 `%LOCALAPPDATA%\PIME\clipboard`
  缓存，插件只存相对路径与预览，因此历史可以整体备份迁移。面板支持搜索、
  全部/文本/图片/链接/文件/收藏页签、缩略图、颜色块、来源应用与时间、备注；
  ↑↓ / 滚轮选择、数字 / 空格 / 回车或鼠标选词，左右切页签，Del 删除，Ctrl+P
  置顶，Esc 关闭。面板打开后直接输入字母/标点即过滤；右键菜单提供复制/粘贴、
  复制为纯文本/文件路径、打开链接、图片另存为、资源管理器定位、备注/编辑、
  JSON 格式化/压缩、去跟踪参数、修复 PDF 换行，以及批量固定/删除和连续粘贴。
  采集类型、图片上限、条数、保留天数、敏感模式（脱敏/不记录/显示）、排除应用、
  点击行为、密度、页签开关和呼出热键都由插件 `settings` 声明；默认 Win+V，
  可改为 Alt+V / Ctrl+Alt+V。Win+V 原本由资源管理器占用，先运行一次
  `pime.exe --clipboard-hotkey`（把 `V` 加进 Explorer 的 `DisabledHotkeys`），
  再重启资源管理器或注销，引擎才能注册这个热键；改选 Alt+V 可立即生效。
  设置窗口的「剪贴板」页可导出/导入备份或清空全部缓存；`pime.exe --clipboard`
  可在无界面下验证插件链的 UPDATE/OPEN/COMMAND/选词。
- 安装器把输入法注册为 zh-CN 的键盘 TIP，并自动加入系统输入法列表。

## 目录

```
src/tsf        TSF 文本服务（注册、键事件、composition、显示属性）
src/ui         候选窗口与模式气泡（纯 Win32/D2D）
src/engine     pime-core 宿主、键语义与候选/剪贴板状态（进程内 worker + 会话）
src/common     日志、设置（注册表）、Win32 工具
src/app        设置窗口与统一入口（--install/--demo/--keys）
src/demo       RichEdit 测试宿主（pime.exe --demo）
src/cli        内核探针（pime.exe --keys）
assets         模式图标
cmake          构建期拷贝二进制（StageBinary）
```

方案包不由本仓库组织：链配方、插件清单和组装都在
`../pime-public-plugin`（`schemes/win/<id>/` + `tools/pack_schemes.py`）。
本仓库构建时只从它的 `dist/schemes/` 取默认的 `pinyin`、`english` 两个包，
拷进 `build/dist/schemes/`。

## 构建

依赖：Visual Studio 2022（MSVC x64）、CMake ≥ 3.25、Ninja；
同级检出的 `../pime-core`、`../pime-android`（提供 WAMR 与 Lua 5.4）和
`../pime-public-plugin`（提供方案包）。

先组装方案包（在 plugin 仓库里，需要 Python 3 + PyYAML）：

```bat
cd ..\pime-public-plugin
cmake -S . -B build\wasm-ndk -G Ninja -DCMAKE_BUILD_TYPE=Release ^
      -DCMAKE_TOOLCHAIN_FILE=cmake/toolchains/wasm32-ndk.cmake
cmake --build build\wasm-ndk --target pime_schemes
```

再构建本仓库：

```bat
build.bat
```

手动方式：

```bat
call "D:\vs\2022\Community\VC\Auxiliary\Build\vcvars64.bat"
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
```

产物全部落在 `build\dist`：前端可执行文件 `pime.exe`、文本服务
`pime_tsf.dll`、内核 `pime_engine.exe`，以及从 plugin 仓库拷来的
`schemes/`（默认只有 `pinyin` 和 `english` 两个方案包）。plugin 仓库路径
可用 `-DPIME_PLUGIN_DIR=...` 覆盖；找不到方案包时配置阶段会报错并给出上面
的命令。

其余方案包（双拼四种、五笔 86、仓颉）在 plugin 仓库的
`dist\schemes\` 里；把某个目录整个拷到 `%LOCALAPPDATA%\PIME\schemes\`，或
在设置窗口「方案包」页点「导入…」选择该目录，即可在方案列表里看到它。

```bat
build\dist\pime.exe            :: 设置窗口
build\dist\pime.exe --install  :: 注册输入法（管理员）
build\dist\pime.exe --demo     :: 测试编辑器
build\dist\pime.exe --keys nihao  :: 无界面内核探针
```

## 试用

```bat
build\dist\pime.exe --demo --pime
```

`--pime` 仅对当前进程启用 PIME 拼音，便于开发验证，不改变系统默认输入法。

## 安装 / 卸载

安装与卸载需要管理员权限：

```bat
build\dist\pime.exe --install
build\dist\pime.exe --uninstall
```

直接运行 `pime.exe` 会打开设置窗口，可保存设置、安装/卸载，或点
「切换到 PIME」立即启用。安装后可在 Win+Space / 语言栏里选择「PIME 拼音」。

外观等宿主设置保存于 `HKCU\Software\PIME`；方案与插件的设置写在
`%LOCALAPPDATA%\PIME\schemes\<id>\custom.cbor`。运行日志写入
`%LOCALAPPDATA%\PIME\pime-<pid>.log`。

## 插件声明的设置项

常规页没有写死的条目。方案包里的插件在 `manifest.yaml` 的 `settings` 中声明
设置，core 解析后通过 `pime_manifest_describe` 交给宿主：

```yaml
settings:
  - key: mode
    type: enum            # bool / int / enum / string / secret
    values: [smart, full, half]
    default: smart
    label: 标点风格        # 控件左侧标题
    description: 智能模式按光标上下文选择全角或半角
    scope: general         # general = 常规页；缺省 advanced 只在插件页出现
    order: 10              # 常规页排序，小的在前
    value_labels: [智能, 全角, 半角]   # 与 values 等长，枚举显示名
```

`scope: general` 且类型为 `bool` / `int` / `enum` 的条目会出现在常规页：
`int` 按 `min` / `max` 画滑杆，`enum` 画分段控件，`bool` 画开关。保存时写进
方案的覆盖层（`custom.cbor`），引擎读到新值立即生效，不需要重启。
`string` / `secret` 仍只在「方案包」页只读展示。

## 实现说明

- 内核链接进 `pime_engine.exe`，与 `pime_tsf.dll` 一起 staging：DLL 从自身所在
  目录启动引擎，引擎也从该目录读 `schemes/`。注册表里的 `Chain` 保存方案 id
  （如 `pinyin.cbor`），引擎再按 id 找到包内的链和插件目录；用户对方案的改动
  写在 `%LOCALAPPDATA%\PIME\schemes\<id>\custom.cbor`，优先于包内原链。
- 宿主只做适配与执行：`pime_tsf.dll` 把每个键（含 Shift 抬起时“另一键是否按下”
  的机械标记）、焦点和光标前后文转发给引擎，并执行引擎回传的
  composition / commit / hide 命令。按键归属由引擎按会话下发 `InputState`
  （键类掩码 + 显式组合键，例如剪贴板里的 Ctrl+P），宿主只按掩码机械匹配，
  不判断拼音、标点、v-mode 或网址。标点前的“先提交预编辑”由 `pime-punctuation-zh`
  通过 core 的 `precommit` 处理（core 重放一次 Space 再重放本键），网址模式由
  `pime-pinyin-parse` 通过 core 的 `strip` 实现；Shift 轻按切中英、Shift+字母大写
  和 compartment 同步属于 TSF 输入连接的平台适配。引擎随 `pime_engine.exe`
  重启即生效，不需要重启宿主进程。
- 只有一个前端 exe：设置窗口、安装器、`--demo` 测试编辑器和 `--keys` 内核
  探针都从 `pime.exe` 进入；安装/卸载按钮用 `runas` 重新启动自身。
- 候选窗口不接收激活（`WS_EX_NOACTIVATE`），鼠标命中检测在分层位图上完成；
  模式气泡 900ms 后自动隐藏。
- 设置窗口没有任何原生控件：卡片、分段选择、下拉菜单、开关和主题预览全部
  用 Direct2D/DirectWrite 绘制，下拉菜单画在窗口内并处理悬停、点击与
  Tab/Enter/Esc 键盘操作。主题设置只影响候选窗口与气泡，设置窗口本身跟随
  系统深浅色。
- 任务栏的中/英图标是一个 TSF 语言栏项：`GetInfo` 返回
  `GUID_LBI_INPUTMODE`（Windows 8+ 的输入指示器只显示这一项），语言栏通过
  `ITfSource::AdviseSink` 挂上 `ITfLangBarItemSink`，切换模式后调用
  `OnUpdate(TF_LBI_ICON | TF_LBI_TEXT | TF_LBI_TOOLTIP)` 让它重取图标。
  `GetIcon` 每次从 `pime_tsf.dll` 资源重新 `LoadImage`，不能返回 `LR_SHARED`
  句柄：语言栏会 `DestroyIcon` 释放收到的图标。
- 中英文状态同时写进线程管理器的 `GUID_COMPARTMENT_KEYBOARD_OPENCLOSE`
  compartment：输入指示器、Ctrl+Space、触摸键盘以及通过 IMM32 兼容层查询
  `ImmGetOpenStatus` 的程序看到的是同一个状态。反向也成立——系统改变该
  compartment（Ctrl+Space、外部 IME 切换）时，`ITfCompartmentEventSink`
  通知我们把引擎、气泡和任务栏图标一起切过去。
- 组合文本的显示属性通过 `GUID_PROP_ATTRIBUTE` 设置，值是
  `ITfCategoryMgr::RegisterGUID` 返回的 atom（`VT_I4`），不是属性对象本身。
- 插件链在空格/回车/鼠标选词时会自行清空拼音缓冲，但数字键选词不会；
  引擎在提交后统一 `Reset` 会话，避免下一键在旧拼音上继续组合。
- 中文标点由方案包里的 `pime-punctuation-zh` 处理：引擎把标点键连同光标前后
  文本（`surrounding_before` / `surrounding_after`）发给插件，插件决定全角 /
  半角与引号；有预编辑时引擎先按空格提交候选，再把标点交给插件，插件不改写
  时引擎把原字符作为提交回给宿主。`v` 开头的数字/表达式模式保留 ASCII 运算符，
  组合中的 `'` 由引擎标记为原始输入（`PIME_KEY_LITERAL`），插件不改写。
- 网址输入模式由 `pime-pinyin-parse` 实现：中文模式下拼音缓冲尚未选词时按 `.`
  （任意内容，`www` 只是其中一种），或 `http` / `https` / `ftp` / `ftps` / `file`
  后按 `:`，插件把缓冲移入 core 的 `strip` 文本条（标「网址」）并进入 URL 模式；
  之后的字母、数字和标点追加到文本条，退格修正，不再解析拼音。空格 / 回车 / Tab /
  方向键 / 删除先提交网址再放行该键，Esc 放弃；网址期间引擎忽略光标前缀，避免
  预测条盖住地址。因此想输入中文句号时先空格选词再按 `.`。
- 拼音光标：`pime-pinyin-parse` 在缓冲里维护插入光标，左右键在拼音中间移动它，
  字母在光标处插入、退格删前一个字节，宿主按引擎回报的 `cursor` 摆放插入符
  （否则 RichEdit 会把光标留在组合起点）。候选高亮改用上下键移动，空格提交
  高亮项、数字直选，翻页仍是 PageUp/PageDown 和 `-`/`=`。
- 注册表：`HKCR\CLSID\{...}\InprocServer32`（Apartment）、CTF 语言配置、
  TSF 分类；输入法列表项通过 `input.dll!InstallLayoutOrTip` 写入，
  卸载时以 `ILOT_UNINSTALL` 标志移除。由于该 API 在刚注册配置的同一进程内
  不生效，安装器会在注册完成后启动一次自身的 `--sync-input-list` 子进程，
  确保输入法列表立即出现。

## 已知限制

- Windows 11 的记事本等 MSIX 打包应用启用了注册表写入虚拟化：TIP 在宿主进程
  内写 `HKCU\Software\PIME` 时，改动只对该应用包私有（应用内切换中英文、
  重启后仍保持），设置窗口看到的是真实注册表的值，两者可能不同。
  普通未打包程序（以及设置窗口本身）没有这个隔离。
- 替换 `pime_tsf.dll` 后，已经在运行的程序仍使用内存里的旧模块：TSF 的进程内
  组件不能被热替换（实测宿主进程会一直持有已加载镜像，切走/切回输入法只会
  重建 TSF 对象，不会重新读磁盘；换文件名重新注册也一样）。重启这些程序或
  注销后即生效，新启动的程序会自动加载新 DLL。

## 许可证

本仓库以 [Apache License 2.0](LICENSE) 授权，版权归 pime 贡献者所有。
复用的 [pime-core](../pime-core)、[pime-public-plugin](../pime-public-plugin)
同样以 Apache 2.0 授权。
