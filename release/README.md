# Windows x64 发行包构建

普通用户可从 [Releases](https://github.com/elapoauwyahareswa-hub/CAXAMCP/releases) 下载 Setup.exe。

在干净的公开源码检出目录中构建。安装 Python 3.12 x64、Visual Studio 2022 C++ 工具链、Windows SDK、CAXA CAPP 2026 x64 开发组件和 Inno Setup 6。打开 x64 Native Tools Command Prompt，切换到仓库根目录。

```bat
python -m pip install pyinstaller==6.21.0 pywin32==312
set "CAXA_DIR=C:\Program Files\CAXA\CAXA CAPP\2026"
call release\build.bat
```

非默认编译器位置可设置 `ISCC` 为 ISCC.exe 全路径。脚本执行离线测试，编译 DLL，生成独立运行目录，复制依赖声明，再运行 stdio 测试和安装包构建。运行前退出使用当前构建目录内 DLL 的程序。`dist\CAXAMCP` 为生成目录，重建时会被替换。

在隔离的 Windows 测试环境中完成安装后，使用下列命令检查。脚本仅在临时用户配置目录中试验写入。桥接检查使用已有会话，不调用文档写入工具。

```bat
python release\smoke.py "%ProgramFiles%\CAXAMCP\CAXAMCP.exe"
python release\check_connector.py "%ProgramFiles%\CAXAMCP\CAXAMCP.exe"
```

确认用户配置合并、重复安装、卸载及已有配置保留。核对 `dist\setup` 下的安装包和 `SHA256SUMS.txt`，只发布这两个附件。版本号在 `setup.iss` 的 `ReleaseVersion` 中定义。发行包不包含 CAXA 本体或其开发接口。
