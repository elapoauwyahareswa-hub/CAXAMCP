# CAXAMCP

面向 Windows 和 CAXA CAPP 2026 的第三方 MCP 服务。Python 服务通过标准输入输出与 MCP 客户端通信，通过本机命名管道连接运行在 CAXA 中的 C++ 插件。

公开版基于 Python 服务 v2.8.6 和桥接插件 v2.8.5，提供 **42 个工具**。仓库只包含通用源码、安装脚本、配置模板和模拟测试。使用者需自行准备合法安装的 CAXA、开发接口及本地文档。

## 能力范围

| 领域 | 主要操作 |
|---|---|
| 文档 | 查询状态、启动、打开副本、切换、保存、关闭、刷新 |
| 表格与卡片 | 查询结构、读写单元格、长文本换行、批量填表、调整顺序、同步页码 |
| 附图 | 读取标注、更新尺寸与文字、调整视图、整理版面 |
| 检查与导出 | 检查一致性、比较文档、定位文本、导出摘要 |
| 几何计算 | 按用户提供的结构化输入检查尺寸链、有限线段和空间约束 |
| 本地知识库 | 列出数据表、按条件只读查询 |

完整工具和参数请通过客户端的 `tools/list` 获取。

## 从源码构建

建议使用 Windows 10 或 11 x64、Python 3.12、Visual Studio 2022 的 C++ x64 工具链和 Windows SDK。CAXA 安装目录下需有 `bin`、`CRX\inc` 和 `CRX\lib`。仓库不分发第三方 DLL、SDK、数据库和编译生成的类型库。

在 Visual Studio 的 **x64 Native Tools Command Prompt** 中进入仓库根目录，按实际安装位置设置变量并编译。

```bat
set "CAXA_DIR=C:\Program Files\CAXA\CAXA CAPP\2026"
call bridge\build.bat
```

输出文件为 `bridge\build\CaxaMcpBridge.dll`。首次安装或替换已注册的插件前，请保存文档并退出 CAXA。在有权写入 CAXA Modules 目录的 PowerShell 窗口中执行下列命令。

```powershell
$dir = 'C:\Program Files\CAXA\CAXA CAPP\2026'
.\install.ps1 -CaxaDir $dir
```

脚本为当前用户注册插件，并复制模块清单。注册表指向本地编译目录，请保留该目录。重启 CAXA 后可在 DLL 同目录检查 `bridge.log`。移动项目后需要重新注册。卸载前先关闭 CAXA，再运行 `.\uninstall.ps1 -CaxaDir $dir`。

## 连接 MCP 客户端

将 [配置模板](mcp_config_example.json) 中的 Python 命令和 `server.py` 绝对路径改成本机位置。使用 WorkBuddy 时，保存后关闭再开启自定义连接器，检查是否显示 42 个工具。

- `CAXA_EXE_PATH` 可以指定 CDRAFT_P.exe 完整路径。
- `CAXA_AUTO_LAUNCH=0` 可关闭默认自动启动。联机自检会显式请求启动。
- 知识库查询可选，需要 `python -m pip install pywin32` 以及匹配 Python 位数的 Microsoft ACE OLE DB Provider。可设置 `CAXA_MDB_PATH` 指定数据库。
- `capp_audit_engineering` 只读本地 `shaft-review/1` JSON。需提供明确坐标系，长度单位为 mm。数据结构见 [模拟测试](tests/test_engineering_audit.py)。该接口不会自动解析图纸。

## 验证

```powershell
python -m unittest discover -s tests -v
python verify_mcp.py
```

第一条运行离线测试。第二条启动 stdio 服务并连接本机 CAXA，检查版本、工具列表、桥接和可选知识库。若当前已打开 CXP，最后一步会读取卡片及附图信息。请用空白文档或可公开的测试副本验证，逐项检查输出。

## 使用边界

文档写入、保存和删除会影响本地文件。建议先调用 `caxa_status` 核对目标，用 `caxa_clone_and_open` 创建副本。切换或关闭文档后重新核对索引，支持 `expected_path` 的接口可同时校验路径。先预览再应用变更，保存后重新打开核对版面。

客户端可能把工具返回的内容交给模型。仅连接可信客户端，留意文件路径、文档摘录和日志的可见范围。审核结果只覆盖已提供的输入与规则，需人工复核。
