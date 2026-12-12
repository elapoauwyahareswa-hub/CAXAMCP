# CAXAMCP

让 WorkBuddy 通过本机 MCP 服务读取 CAXA CAPP 2026 文档、编辑卡片、整理附图、比较两个版本并导出摘要。适用于 **Windows x64**，是独立的第三方项目。

**公开版** · [Python 服务 v2.8.6](mcp_server/server.py) · [C++ 桥接插件 v2.8.5](bridge/CaxaMcpBridge.cpp) · **42 个工具**

[下载安装包](#download) · [源码编译](#install) · [WorkBuddy 配置](#workbuddy) · [第一次使用](#first-use) · [42 个工具详解](#tools) · [常见问题](#troubleshooting) · [升级与卸载](#maintenance)

<a id="download"></a>
## 直接安装 · Windows x64

**[下载安装包 CAXAMCP-2.8.6-Windows-x64-Setup.exe](https://github.com/elapoauwyahareswa-hub/CAXAMCP/releases/download/v2.8.6/CAXAMCP-2.8.6-Windows-x64-Setup.exe)** · [校验值](https://github.com/elapoauwyahareswa-hub/CAXAMCP/releases/download/v2.8.6/SHA256SUMS.txt) · [所有版本](https://github.com/elapoauwyahareswa-hub/CAXAMCP/releases)

安装包已内置 Python 运行环境、服务、原生桥接 DLL 和 WorkBuddy 配置助手。**无需自行编译，也无需单独安装 Python、Git、Visual Studio 或开发 SDK。** 需要已安装、能正常启动的 CAXA CAPP 2026 x64 和安装权限。可选的知识库查询仍需要本地数据库及匹配的 ACE OLE DB Provider。

1. 下载 Release 的 `Setup.exe`。GitHub 自动生成的 `Source code` 压缩包用于开发。此安装包未做代码签名，建议先用下方命令校验。
2. 保存文档，退出 CAXA 和 WorkBuddy。双击安装包，核对自动识别的 CAXA 安装根目录，点击**安装**。默认部署到 `C:\Program Files\CAXAMCP`。若此前使用源码版，请先按旧版说明卸载用户级插件，避免它优先加载。
3. 完成页保留**为当前用户添加 WorkBuddy 连接器**。助手向 `%USERPROFILE%\.workbuddy\mcp.json` 合并配置。若同名配置不同或 JSON 格式异常，助手会保留原文件并提示处理。
4. 启动 CAXA，打开一份空白 CXP。通过 **开始菜单 → CAXAMCP → 检查连接** 确认工具数为 42、桥接版本为 2.8.5。重新启动 WorkBuddy，查看自定义连接器，然后按[第一次使用](#first-use)发起只读测试。
5. 如未选择自动接入，在自己的 Windows 账户下使用开始菜单中的 **连接 WorkBuddy**。也可手动合并安装目录里的 `workbuddy.example.json`。本地 stdio 命令是 `CAXAMCP.exe` 的绝对路径，参数为空。不要再添加 `server.py` 参数。

在下载目录用 PowerShell 检查文件。将输出与上方 `SHA256SUMS.txt` 中的值逐位比对。

```powershell
Get-FileHash .\CAXAMCP-2.8.6-Windows-x64-Setup.exe -Algorithm SHA256
```

**升级与卸载** · 升级前退出两个应用，再运行新版安装包。卸载前可在开始菜单中点击 **移除 WorkBuddy 连接**，再通过 Windows 的“已安装的应用”卸载。安装器仅自动清理本账户中由助手添加且内容仍匹配的配置项。其他账户请分别移除。插件日志位于 DLL 同目录或 `%LOCALAPPDATA%\CAXAMCP\bridge.log`。

## 从哪里开始

| 想做什么 | 最短路径 |
| --- | --- |
| 安装包用户 | [下载](#download) → 安装并连接 → 检查连接 → 新建 WorkBuddy 任务 |
| 源码用户 | 下载源码 → 编译插件 → 注册插件 → 运行联机自检 → 配置 WorkBuddy |
| 只查看文档 | 查连接状态 → 核对完整路径 → 读卡片树 → 读指定卡片 |
| 修改一段文字 | 复制到新文件 → 查表结构 → 写目标单元格 → 回读并检查版面 |
| 比较两个版本 | 打开两份文件 → 按路径确认索引 → 比较差异 → 按需导出报告 |
| 只验证安装环境 | [离线测试](#verify)可先运行，连接 CAXA 后再做联机自检 |

WorkBuddy 通过 `stdio` 启动本地服务。服务通过 Windows 本机命名管道调用 CAXA 进程中的插件。**不需要配置 HTTP 地址、监听端口或给本服务填写 API 密钥**。在客户端看到工具列表只能说明 Python 服务已经启动。要确认插件也已连通，请查看 `caxa_status` 的返回值。

> [!WARNING]
> **第一次写入请使用可丢弃的副本。** `caxa_clone_and_open` 默认允许覆盖目标，请指定 `overwrite=false`。`capp_batch_fill_process_table` 默认清理旧内容。支持 `dry_run` 的工具默认直接执行，预览必须显式传 `dry_run=true`。导出时也请使用新文件名。

<a id="install"></a>
## 1. 从源码安装部署（可选）

使用安装包的用户可直接跳到[第一次使用](#first-use)。开发者构建发行包的方法见[打包说明](release/README.md)。

### 1.1 准备环境

| 组件 | 需要准备的内容 |
| --- | --- |
| Windows | 建议 Windows 10 或 11 x64。用日常运行 WorkBuddy 和 CAXA 的 Windows 账户注册插件。 |
| CAXA | 已安装并可正常启动的 CAXA CAPP 2026 x64。安装目录应包含 `bin`、`Modules`、`CRX\inc`、`CRX\lib`。 |
| 编译工具 | Visual Studio 2022 或其 Build Tools，安装“使用 C++ 的桌面开发”、MSVC x64 工具链和 Windows SDK。 |
| Python | 建议使用 64 位 Python 3.12。基础服务使用标准库。WorkBuddy 应使用与自检相同的解释器。 |
| 知识库（可选） | 本地 MDB、与 Python 位数匹配的 Microsoft ACE OLE DB Provider 和 `pywin32`。只使用文档功能时可跳过。 |

仓库提供源码和脚本。CAXA 安装包、开发接口和数据库需自行准备。仓库不附带预编译 DLL，按下面的步骤在本机生成。

### 1.2 下载源码并核对路径

以下示例统一把仓库放在 `C:\CAXAMCP`。可以改用其他有写权限的目录，后面的编译命令和 WorkBuddy 配置也要同步修改。已下载 ZIP 的用户解压后进入包含 `install.ps1` 的目录即可。

在 **PowerShell** 中运行以下命令。

```powershell
git clone https://github.com/elapoauwyahareswa-hub/CAXAMCP.git C:\CAXAMCP
Set-Location C:\CAXAMCP
python -c "import sys,struct; print(sys.executable); print(sys.version); print(struct.calcsize('P')*8)"
```

记下第一行打印的 `python.exe` 完整路径。再核对 CAXA 安装根目录，下面的 `$dir` 应指向包含 `bin` 的那一级。

```powershell
$dir = 'C:\Program Files\CAXA\CAXA CAPP\2026'
@('bin\CDRAFT_P.exe', 'bin\CappService.dll', 'bin\DbCAPPCard.dll',
  'bin\DbCappText.dll', 'bin\DbAnnotate.dll', 'bin\DbText.dll',
  'CRX\inc\crxdocman.h', 'CRX\lib\CrxEdApi.lib', 'Modules') |
  ForEach-Object { [pscustomobject]@{ Path = $_; Exists = Test-Path (Join-Path $dir $_) } }
```

如果有 `False`，先确认实际安装路径和开发组件。可先在仓库根目录执行 `python -m unittest discover -s tests -v` 验证 Python 环境。

### 1.3 编译 x64 插件

从 Windows 开始菜单打开 **x64 Native Tools Command Prompt for VS 2022**。下面是 **CMD** 命令。若先前已加载这个目录中的插件，先保存文档并退出 CAXA，避免旧 DLL 被占用。

```bat
cd /d C:\CAXAMCP
set "CAXA_DIR=C:\Program Files\CAXA\CAXA CAPP\2026"
where cl.exe
call bridge\build.bat
echo %ERRORLEVEL%
```

最后一行应为 `0`，并生成 `bridge\build\CaxaMcpBridge.dll`。如果编译失败，即使目录中有上次遗留的 DLL，也请先解决错误再继续。`CAXA_DIR` 仅供[编译脚本](bridge/build.bat)使用。

### 1.4 注册并加载插件

保存文档并退出 CAXA。在有权写入 `Modules` 目录的 **PowerShell** 中执行以下命令。如需提升权限，请使用同一个 Windows 账户。

```powershell
Set-Location C:\CAXAMCP
$dir = 'C:\Program Files\CAXA\CAXA CAPP\2026'
.\install.ps1 -CaxaDir $dir
Test-Path (Join-Path $dir 'Modules\CaxaMcpBridge.info')
```

[安装脚本](install.ps1)把 COM 插件注册到当前用户的 `HKCU`，并把模块清单复制到 `Modules`。确认脚本显示的 DLL 路径正确，最后一行返回 `True`。**注册表直接引用仓库内的 DLL**，安装后请保留编译目录。

重新启动 CAXA，打开一份空白或模拟 CXP 文档。若需要查看插件启动记录，在仓库根目录运行 `Get-Content .\bridge\build\bridge.log -Tail 30`。日志位于 DLL 同目录。

<a id="verify"></a>
### 1.5 运行离线与联机自检

```powershell
Set-Location C:\CAXAMCP
$env:PYTHONIOENCODING = 'utf-8'
python -m unittest discover -s tests -v
python .\verify_mcp.py
```

第一条测试使用[模拟输入](tests)，通过时末尾显示 `OK`。第二条运行[联机自检](verify_mcp.py)，会主动请求启动或复用 CAXA。**逐项看输出**，可选知识库失败或没有活动 CXP 时，脚本仍可能正常退出。

| 自检阶段 | 正常结果及含义 |
| --- | --- |
| 1. `initialize` | 服务名 `caxa-capp-2026-mcp`，版本 `2.8.6`。 |
| 2. `tools/list` | 返回本公开版的 42 个工具。 |
| 3. 状态与启动 | `caxa_status` 和 `caxa_launch` 返回 `ok=True`，桥接版本 `2.8.5`。两个组件版本号不同是正常的。 |
| 4. 知识库 | 已配置时 `kdb_list_tables` 返回 `ok=True`。可选依赖缺失时单独排查。 |
| 5. 文档读取 | 有活动 CXP 时，查看卡片总数和附图读回状态。没有活动 CXP 时会跳过这项实读，打开测试文档后重跑。 |

如需使用知识库，先在上面同一个 Python 环境执行 `python -m pip install pywin32`，并确认系统可使用 `Microsoft.ACE.OLEDB.12.0`。数据库默认从 CAXA 安装目录下的 `Database\DataBase-CN.mdb` 读取，支持通过 `CAXA_MDB_PATH` 改用其他本地路径。

<a id="workbuddy"></a>
## 2. 在 WorkBuddy 中配置源码版

以下命令和 JSON 适用于从源码运行。安装包用户请使用[安装向导或生成的配置](#download)。

### 2.1 添加本地连接器

1. 打开 WorkBuddy 桌面端，进入左侧 **专家·技能·连接器 → 连接器**，点击右上角 **自定义连接器**。
2. 添加本地 MCP 服务。若界面提供传输类型，选择 **stdio**。若显示配置编辑器，按下一节填写 JSON。部分版本的入口在 **插件 → MCP 服务器 → 配置 MCP**。
3. 希望所有工作区复用时选用户级。只在一个项目中启用时选项目级。同一个服务选择一种作用域即可，避免同名配置互相干扰。
4. 保存并启用 `caxa-capp-2026`。等待工具加载，检查是否识别到 42 个工具。若手动禁用了部分工具，已启用数量会相应减少。

不同版本的入口可查阅 WorkBuddy 官方[连接器说明](https://www.codebuddy.cn/docs/workbuddy/From-Beginner-to-Expert-Guide/Function-Description/Connector)和 [MCP 配置指南](https://www.codebuddy.cn/docs/workbuddy/From-Beginner-to-Expert-Guide/Function-Description/MCP-Guide)。

### 2.2 复制配置

以下是完整 `mcp.json` 示例。请用第 1.2 节打印的实际 Python 路径替换 `command`，并检查 `args` 里的脚本路径。若已有其他连接器，只将 `caxa-capp-2026` 这一项合并到现有 `mcpServers` 下，保留其他配置。

```json
{
  "mcpServers": {
    "caxa-capp-2026": {
      "command": "C:\\Python312\\python.exe",
      "args": ["C:\\CAXAMCP\\mcp_server\\server.py"],
      "env": {
        "PYTHONIOENCODING": "utf-8",
        "CAXA_AUTO_LAUNCH": "1",
        "CAXA_START_MINIMIZED": "0",
        "CAXA_LAUNCH_TIMEOUT": "45"
      }
    }
  }
}
```

- **使用表单时**，名称填 `caxa-capp-2026`，命令填 `python.exe` 的完整路径，参数里单独添加一项 `server.py` 的完整路径，环境变量按上例逐项填写。普通路径输入框用单个反斜杠，JSON 字符串中用两个。
- **直接编辑文件时**，用户级路径为 `%USERPROFILE%\.workbuddy\mcp.json`，项目级路径为 `<项目目录>\.workbuddy\mcp.json`。只需要其中一处。项目级配置应放在自己信任的工作区。
- [仓库配置模板](mcp_config_example.json)使用 `python` 命令。若终端能运行而 WorkBuddy 启动失败，优先改为解释器绝对路径。WorkBuddy 会自行启动服务，无需另开终端常驻运行 `server.py`。

<details>
<summary>可选：用 PowerShell 生成本机路径已填好的配置</summary>

进入仓库根目录执行以下命令。它只向终端打印 JSON，不改写 WorkBuddy 配置。请确认 `python` 指向自检使用的解释器。

```powershell
Set-Location C:\CAXAMCP
$cfg = Get-Content -Raw -Encoding UTF8 .\mcp_config_example.json | ConvertFrom-Json
$entry = $cfg.mcpServers.'caxa-capp-2026'
$entry.command = (python -c "import sys; print(sys.executable)").Trim()
$entry.args = @((Resolve-Path .\mcp_server\server.py).Path)
$cfg | ConvertTo-Json -Depth 8
```

</details>

### 2.3 环境变量与重载

| 变量 | 默认行为 | 何时需要调整 |
| --- | --- | --- |
| `PYTHONIOENCODING` | 模板指定 `utf-8` | 保持中文和特殊符号的输入输出编码一致。 |
| `CAXA_AUTO_LAUNCH` | `1` | 设为 `0` 可关闭默认自动拉起。显式调用 `caxa_launch` 仍会请求启动。 |
| `CAXA_START_MINIMIZED` | `0` | 设为 `1` 请求最小化启动。首次排错建议保留窗口。 |
| `CAXA_LAUNCH_TIMEOUT` | `45` 秒 | 冷启动较慢时可调大。单次调用也可指定 `wait_seconds`。 |
| `CAXA_EXE_PATH` | 自动查找 | 多版本并存或非标准目录时，指向目标 `bin\CDRAFT_P.exe`。 |
| `CAXA_MDB_PATH` | 自动推导 | 自定义知识库时填写 MDB 文件完整路径。 |

**更换脚本、修改路径或更新配置后**，在自定义连接器中关闭再开启该服务，随后新建任务。若仍显示旧工具清单，完全退出并重新启动 WorkBuddy。只改 Python 文件时无需替换 DLL。修改桥接插件则按[升级步骤](#maintenance)操作。

<a id="first-use"></a>
## 3. 第一次使用

在 CAXA 中打开空白或模拟文档，然后在 WorkBuddy 新建任务。下面的提示词可以直接复制。请先替换示例路径，避免向模型提供不应外发的文件内容。

### 3.1 确认服务读到了哪个窗口

> 只使用 caxa-capp-2026 连接器。先调用 caxa_status，设置 auto_launch=false。告诉我桥接是否在线、桥接版本、已打开的文档路径和索引、当前活动文档。若离线就停止，不打开或更改文件。

检查 `bridge_online`、`bridge_version`、`active_doc_path` 和 `documents`。看到 `bridge_online=true` 后，核对列表里每个文档的 `index` 和 `path`。如果返回离线，按[故障排查](#troubleshooting)处理。

### 3.2 读取卡片并定位文字

> 仅查看当前活动的测试文档。先用 caxa_status 确认路径，再用 capp_get_card_tree 列出前五张卡片的索引、名称和层级。用 capp_find_and_locate 查找“示例文本”，按表头、正文、附图归类。报告命中位置和是否截断，不修改、不导出。

如果需要查看一张卡片的具体结构，可以继续发下面这条。

> 读取刚才首个命中的卡片。先调 capp_get_card_schema，再调 capp_read_card 并包含空单元格。告诉我表名、列名、行号和当前值。若命中附图，改用 capp_get_sketch_entities 获取实体编号和文字。找不到就说明缺少什么信息。

### 3.3 只在副本中预览修改

> 请把 C:\Demo\source.cxp 复制为 C:\Demo\review.cxp 并打开。使用 caxa_clone_and_open，明确设置 overwrite=false。若目标已存在就停止。复制后重新确认副本路径和索引，仅对副本中第一张有正文表格的卡片运行 capp_optimize_table_layout，设置 dry_run=true。报告预计影响、行数是否足够及是否需要续页。不要实际改表、保存或关闭文档。

确认预览后，可以明确指定一次实际修改。

> 只处理上次预览的副本和那张卡片。重新确认路径、卡片名称和索引，任何一项改变都停止。按原参数执行排版，把 dry_run 改为 false。回读正文并刷新视图，列出变更和待人工检查的地方。先不要保存。

### 3.4 对照两个版本

> 仅比较已打开的 C:\Demo\left.cxp 和 C:\Demo\right.cxp。先按路径匹配两个索引，两者必须唯一。用 capp_compare_processes 比较公共信息、条目增删和顺序变化，按左侧原值、右侧新值、所在位置输出。不要设置 output_md_path，不写入任何文件。

### 3.5 怎样读懂参数

| 参数或返回值 | 使用方法 |
| --- | --- |
| `doc_index`、`expected_path` | 单文档接口通常默认 `doc_index=-1`，指当前活动文档。多文档操作请同时给出实际索引和完整路径。关页后索引可能变化，应重新查询。 |
| `card_index`、`op_no` | `card_index` 从 0 开始，取自卡片树。`op_no` 是文档内的编号字符串，保留前导零。移动、删除或重开后重新读树。 |
| `table_name`、`column_name`、`row` | `__HEAD__` 指表头，`__MAIN__` 指主表。表头行通常为 0。正文列名和行号以实际读回值为准，不用界面显示页码代替。 |
| `pid`、`kind` | 来自附图读取结果的实体编号和类型。修改前确认当前卡片与实体对应，重开后重新获取。 |
| `dry_run` | 仅下表标有“可预览”的 9 个工具支持。传 `true` 查看计划或统计，默认 `false` 会执行。预览不会验证最终屏幕排版。 |
| `ok` 与明细 | `ok=true` 表示本次调用完成。仍应核对命中数、跳过项、截断标志和子操作结果。审核还要看 `coverage` 中的未覆盖项。 |

<a id="tools"></a>
## 4. 42 个工具详解

编号与本版 `tools/list` 顺序一致。表中“写入”表示可能修改打开的文档或本地文件。“可预览”也属于写入工具。“界面”表示改变活动窗口或显示状态。带输出路径的工具可能直接写磁盘，不依赖保存 CXP。

[01–08 文档](#documents) · [09–19 卡片与表格](#cards) · [20–25 附图与查询](#query) · [26–35 批量操作](#batch) · [36–42 排版与审核](#review)

<a id="documents"></a>
### 01–08 · 连接与文档管理

| 编号与工具 | 影响 | 功能、主要参数及注意事项 |
| --- | --- | --- |
| 01 `caxa_status` | 状态 | 查询桥接、程序路径、活动文档及打开的文档列表。默认可能启动 CAXA。只想探测时传 `auto_launch=false`。 |
| 02 `caxa_launch` | 启动 | 启动或复用 CAXA，等待桥接就绪。`file_to_open` 指定启动时打开的文件，`minimized` 控制窗口，`wait_seconds` 控制等待时间。 |
| 03 `caxa_open_document` | 打开 | 用 `path` 打开已有文档或图纸，`new_doc` 默认 `true`。打开后重新查活动路径。卡片接口需要相应的 CXP 文档结构。 |
| 04 `caxa_clone_and_open` | 写文件 | 从 `source_path` 复制到 `target_path` 并打开。复制的是磁盘文件，源窗口未保存的改动不会随之复制。两路径须不同，建议显式传 `overwrite=false`。 |
| 05 `caxa_save_document` | 写文件 | 省略 `path` 时保存到当前路径，指定路径时请求另存，返回后核对 `saved_path`。文件名含“原始”时默认拦截，`confirm_overwrite_original` 控制该保护。其他命名也需自行防覆盖。 |
| 06 `caxa_activate_document` | 界面 | 按 `doc_index` 或 `path` 切换已打开的文档并刷新。切换后用状态查询确认活动标签。 |
| 07 `caxa_close_document` | 关闭 | 仅关闭目标文档。默认 `discard_changes=false`，有未保存修改时拒绝关闭。仅在明确要丢弃更改时设为 `true`。 |
| 08 `caxa_refresh_view` | 界面 | 请求重绘目标视图。适合在批量写入后检查显示效果，不会代替保存、重新打开或内容核查。 |

<a id="cards"></a>
### 09–19 · 公共信息、卡片与表格

| 编号与工具 | 影响 | 功能、主要参数及注意事项 |
| --- | --- | --- |
| 09 `capp_get_common_info` | 只读 | 读取文档级字段和值。用于确认可用字段名、空值和当前公共信息，作为后续更新依据。 |
| 10 `capp_set_common_info` | 写入 | 通过 `updates` 字段映射更新公共信息。`sync_cards=true` 默认同步关联卡片，`auto_convert_symbols` 控制符号转换。只改公共信息时关闭同步。 |
| 11 `capp_get_card_tree` | 只读 | 返回文档中的卡片顺序、索引、名称及模板等信息。`filter_keyword` 可缩小返回范围。调序和删除前后建议各读一次完整树。 |
| 12 `capp_get_card_schema` | 只读 | 按 `card_index` 查看表头字段、正文表名、列名及示例值。写表之前用它确认模板结构。 |
| 13 `capp_read_card` | 只读 | 按 `card_index` 读取表头和正文单元格。`include_empty=true` 可保留空单元格，便于判断空行和写入位置。 |
| 14 `capp_write_cells` | 写入 | 在一张卡片上批量更新 `edits`。每项指定 `column_name` 和 `text`，建议同时明确 `table_name`、`row`。适合精确修改少量单元格。 |
| 15 `capp_write_wrapped_lines` | 写入 | 将 `text` 按显示宽度拆成连续多行，从 `start_row` 写入指定卡片。`max_halfwidth` 默认 42，可带 `step_no` 和 `equipment`。先检查后续行是否已有内容。 |
| 16 `capp_add_table_rows` | 写入 | 在允许动态扩展的表格中，从 `at_row` 插入 `count` 行，默认 1 行。固定版式可能拒绝插行，改用已有空行或续页。 |
| 17 `capp_rename_card` | 写入 | 用 `new_name` 修改指定 `card_index` 的卡片名称。若还需要改表头字段，请分别读回确认。 |
| 18 `capp_move_card` | 写入 | 按 `action` 前移、后移、置于目标前后或交换。可选 `prev`、`next`、`before`、`after`、`swap`，后三种需 `target_card_index`。需要联动流程和页码时看工具 27。 |
| 19 `capp_switch_card` | 界面 | 在目标文档内切换到指定 `card_index`，便于人工核对卡片画面。切换文档本身用工具 06。 |

<a id="query"></a>
### 20–25 · 附图实体、查找替换与知识库

| 编号与工具 | 影响 | 功能、主要参数及注意事项 |
| --- | --- | --- |
| 20 `capp_get_sketch_entities` | 只读 | 读取指定卡片中的尺寸、文字、粗糙度和形位公差等实体。`filter_text` 可筛选，`max_items` 默认 500。核对 `pid`、显示文本和独立公差字段。 |
| 21 `capp_update_sketch_entities` | 写入 | 对 `card_index` 中的 `edits` 批量更新。优先按 `pid` 和 `kind` 定位。可改 `base_value`、`text`、`tol_up`、`tol_down` 等，只有确认需要清除旧公差时才用 `clear_tol`。 |
| 22 `capp_batch_replace` | 写入 | 按 `rules` 中的 `old`、`new` 做全文替换。默认覆盖公共信息、单元格和附图。用 `include_common`、`include_cells`、`include_entities` 限定范围。无预览，先用工具 41 查命中。 |
| 23 `kdb_list_tables` | 只读 | 列出本地知识库表名，`keyword` 可选，服务最多返回 200 个表名。用于确认工具 24 的准确表名。 |
| 24 `kdb_query` | 只读 | 用 `table_name` 读取列和记录，`keyword` 在各列文本中筛选，`limit` 默认 30。当前实现只在数据库返回的前 200 行中筛选，未命中不代表整表没有。 |
| 25 `capp_get_sop_guide` | 只读 | 无需参数，返回内置的七步文档操作指南。适合让 WorkBuddy 先说明操作顺序，再按用户指定范围执行。 |

<a id="batch"></a>
### 26–35 · 批量更新、一致性检查与导出

| 编号与工具 | 影响 | 功能、主要参数及注意事项 |
| --- | --- | --- |
| 26 `capp_flip_sketch_orientation` | 可预览 | 用 `op_no`、`card_index` 或 `card_indices` 选图。`mode` 可选水平镜像、垂直镜像、旋转 180° 或平移，平移用 `dx`、`dy`。默认开启 `sync_instruction_card` 和 `auto_relayout`，单独变换时核对关联文字及自动排版范围。 |
| 27 `capp_reorder_operations` | 写入 | 按 `op_no` 或 `card_index` 调整卡片组，`action` 与工具 18 类似。涉及目标时给 `target_op_no` 或 `target_card_index`。默认同步流程并重编页码，只有需要改编号时才传 `op_no_mapping`。执行后检查每个关联结果。 |
| 28 `capp_batch_update_drawing_info` | 可预览 | 批量更新文档标识和公共字段。例如用 `old_doc_no`、`new_doc_no` 对应旧值和新值。`extra_replacements` 可追加替换，`include_sketches` 默认开启。预览时核对映射是否过宽。 |
| 29 `capp_batch_update_header_field` | 可预览 | 用 `updates` 修改多张卡片的表头。可按 `card_indices`、`op_nos`、`template_keyword` 筛选，或用 `match_field` 和 `match_value` 限制原值。没有过滤条件时可能涉及全书。 |
| 30 `capp_batch_update_dimensions` | 可预览 | 用 `match_text` 或 `match_regex` 查找附图标注。可做子串替换、指定 `new_base_value`、增加 `delta_mm` 或更新上下偏差。先用 `card_indices` 限定卡片，检查修改前后的值。 |
| 31 `capp_sync_process_flow` | 可预览 | 对照卡片树检查流程表。默认 `update_matching` 按编号更新匹配行，`rebuild_all` 按当前顺序重建。可指定 `flow_card_indices`。重建前检查可用行数和没有对应卡片的行。 |
| 32 `capp_renumber_pages` | 可预览 | 根据当前顺序重算总页码、总页数及组内页码。`start_page` 默认 1，`include_cover` 默认包含封面。适合在增删或移动后复核。 |
| 33 `capp_audit_process` | 只读 | 核查残留关键词、表头一致性、页码、流程差异、重复编号、超宽内容和附图标注。可传 `forbidden_keywords`、`controls`、`expected_dimensions` 和 `expected_tolerances`。`compact=true` 精简明细。先看 `coverage`，再看各项警告。 |
| 34 `capp_delete_card` | 删除 | 按 `card_index` 删除目标卡片，默认 `renumber_pages=true`。没有预览。执行前核对名称、所属组和续页，执行后重新读树并检查页码。 |
| 35 `capp_export_summary` | 写文件 | 把公共字段和卡片摘要写到 `output_path`。`format` 为 `markdown`、`json` 或 `csv`。`include_steps` 默认开启，`include_sketches` 默认关闭。导出内容随格式变化，目标文件可能被覆盖。 |

<a id="review"></a>
### 36–42 · 排版、比较、检索与工程审核

| 编号与工具 | 影响 | 功能、主要参数及注意事项 |
| --- | --- | --- |
| 36 `capp_optimize_sketch_layout` | 可预览 | 整理附图布局、文字高度、标注和越界元素。`layout_mode` 可选 `smart_components` 或 `whole_sketch`，`detail_order` 控制局部图排序。可选单卡、多卡或 `op_no`。省略范围时可能处理全部附图，传主卡时可能转到关联附图。 |
| 37 `capp_optimize_table_layout` | 可预览 | 将过长文本按列宽重新分行，`max_halfwidth` 和 `equip_max_halfwidth` 分别控制两列宽度。指定 `card_index` 可先检查单卡。关注 `needs_continuation_cards`，确认内容是否超出现有容量。 |
| 38 `capp_batch_fill_process_table` | 写入 | 用 `card_index` 或 `op_no` 选卡，一次写入 `steps` 数组。每项必填 `content`，可带 `step_no`、`equipment`。默认 `start_row=0`、`clear_existing=true` 可能清空整表各列。设为 `false` 仍会改写目标区域，改单格用工具 14。 |
| 39 `capp_compare_processes` | 只读或导出 | 比较已打开的两份文档。`doc_index_a` 为基准，`doc_index_b` 为对照。检查公共字段、条目增删、名称变化和顺序差异。传 `output_md_path` 会写 Markdown 文件，不传则只返回结果。 |
| 40 `capp_standardize_formatting` | 可预览 | 统一单元格符号与空白，检查和调整附图文字、标注样式。`fix_cells` 和 `fix_sketches` 默认均开启。可关掉其中一项，分开预览和执行。 |
| 41 `capp_find_and_locate` | 只读 | 按 `keyword` 返回命中字段、卡片、行列或附图实体位置。`scope` 支持 `all`、`common`、`headers`、`cells`、`sketches`。默认忽略大小写，最多 80 项。若 `truncated=true`，缩小范围或调整 `max_hits`。 |
| 42 `capp_audit_engineering` | 只读 | 对 `case_path` 指定的本机 JSON 计算尺寸链极值、有限孔段关系、轴线偏差及支承和可达性约束。`expected_sha256` 校验输入包，`detail=true` 展开数值，`include_excerpts=true` 附带原文摘录。无需启动 CAXA。 |

### 两个审核接口怎么选

- **审核已打开的 CXP** 用工具 33。检查范围取决于已读卡片、可识别标注及你提供的对照值。`expected_tolerances` 中的有符号偏差按 **[上偏差, 下偏差]** 填写。
- **单独验算结构化数据** 用工具 42。输入必须是本机 JSON 绝对路径，文件不大于 4,000,000 字节。统一使用毫米，并说明坐标系。该接口不直接读取 PDF、CXP 或三维模型。`dev` 按 **[下偏差, 上偏差]** 填写，`band` 按 **[绝对下限, 绝对上限]** 填写。

以下是可以单独验证工具 42 的纯数学示例。将内容以 UTF-8 保存为 `C:\Demo\check.json`，再让 WorkBuddy 只调用 `capp_audit_engineering`，传入该文件路径并设置 `detail=true`。

```json
{
  "schema": "shaft-review/1",
  "unit": "mm",
  "frame": "一维模拟坐标，向右为正",
  "variables": {
    "A": {"value": 10, "dev": [-0.1, 0.2]},
    "B": {"value": 6, "dev": [0, 0.3]}
  },
  "chains": [
    {"id": "demo", "terms": [["A", 1], ["B", -1]], "band": [3.7, 4.2]}
  ]
}
```

正确结果为 `A − B = 4`，极值范围 `[3.6, 4.2]`。下限低于允许的 3.7，明细中应出现 `RANGE`，提示 `CHAIN-RANGE`。此示例没有提供孔系或装夹信息，这两部分会列为未覆盖。返回成功不表示所有检查通过。

<a id="troubleshooting"></a>
## 5. 常见问题

| 现象 | 建议按顺序检查 |
| --- | --- |
| 找不到 `cl.exe` 或编译目标不是 x64 | 打开 VS 的 x64 原生工具命令提示符，确认安装了 C++ 桌面工作负载和 Windows SDK。 |
| 缺少 `crxdocman.h`、`CrxEdApi.lib` 或导入 DLL 失败 | 在运行编译命令的同一个 CMD 窗口中检查 `CAXA_DIR`，再核对第 1.2 节的文件清单。 |
| 安装时拒绝访问或找不到 Modules | 确认 `-CaxaDir` 指向安装根目录，当前账户有目录写权限。检查安装脚本输出的清单和注册路径。 |
| WorkBuddy 找不到工具或显示旧数量 | 检查 JSON 语法、解释器和脚本绝对路径。排除用户级与项目级同名配置。重启自定义连接器，新建任务，再与 `verify_mcp.py` 的第 2 步对照。 |
| 有 42 个工具但桥接离线 | 确认 CAXA 已启动并已打开测试 CXP，处理阻塞启动的对话框。核对注册账户、清单、DLL 路径及 `bridge.log` 是否有 `PipeServerThread started`。 |
| 启动了错误版本或等待超时 | 在连接器环境变量中设置 `CAXA_EXE_PATH`，确认可手动启动并打开文档。按需增加超时，重启连接器。 |
| 路径不匹配、找不到卡片或文本没变化 | 重新查询状态和卡片树。确认没有同时开关文档，核对表名、列名和行号。检查是否只做了预览、是否有跳过项，最后刷新视图。 |
| 显示乱码、查不到知识库 | 先检查 `PYTHONIOENCODING` 和解释器。知识库另查 `CAXA_MDB_PATH`、`pywin32` 和 ACE Provider 的位数及可用性。 |
| 批量操作返回部分失败 | 先回读文档，不要直接重复整批操作。记录已经完成的项，必要时从未修改的副本重新开始。 |

<a id="maintenance"></a>
## 6. 源码版升级与卸载

| 变更 | 操作 |
| --- | --- |
| 只更新 Python 服务或连接器配置 | 更新后关闭再开启 WorkBuddy 自定义连接器，新建任务，核对工具数并重新查询状态。 |
| 更新 C++ 插件或移动项目目录 | 保存文档、退出 CAXA，再编译、重新运行安装脚本、启动 CAXA。移动目录后同时更新 `server.py` 路径。重新检查日志和自检结果。 |
| 移除服务 | 先在 WorkBuddy 停用并移除对应连接器。保存文档并退出 CAXA，再用注册时的 Windows 账户运行下方命令。 |

```powershell
Set-Location C:\CAXAMCP
.\uninstall.ps1 -CaxaDir 'C:\Program Files\CAXA\CAXA CAPP\2026'
```

[卸载脚本](uninstall.ps1)移除当前用户的插件注册项和安装目录中的模块清单，保留本地仓库。若要删除仓库目录，请先确认没有需要保留的文件。

## 7. 数据边界与源码入口

服务与插件在本机运行。WorkBuddy 可能会把工具结果提交给所选模型，内容可能包括绝对路径、文档正文、附图文字和数据库记录。只在有权使用的环境中连接，按需限制返回范围。对外分享日志前检查路径和内容。

| 入口 | 可查内容 |
| --- | --- |
| [server.py](mcp_server/server.py) · [caxa_client.py](mcp_server/caxa_client.py) | 工具注册、参数结构、路径校验、启动与本机通信 |
| [workflows.py](mcp_server/workflows.py) · [layout_tools.py](mcp_server/layout_tools.py) | 批量更新、卡片调序、排版、检索和对比 |
| [process_audit.py](mcp_server/process_audit.py) · [engineering_audit.py](mcp_server/engineering_audit.py) | 文档检查、几何计算和输入校验 |
| [kdb_reader.py](mcp_server/kdb_reader.py) · [bridge](bridge) | 知识库访问及原生桥接实现 |
