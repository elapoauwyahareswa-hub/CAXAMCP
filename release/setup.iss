#define ReleaseVersion "2.8.6"
#define ClassRoot "Software\Classes\CLSID\{A7B8C9D0-1234-4F56-9A7B-8C9D0E1F2026}"
[Setup]
AppId=org.caxamcp.windows
AppName=CAXAMCP
AppVersion={#ReleaseVersion}
AppPublisher=CAXAMCP
AppPublisherURL=https://github.com/elapoauwyahareswa-hub/CAXAMCP
AppSupportURL=https://github.com/elapoauwyahareswa-hub/CAXAMCP/issues
AppUpdatesURL=https://github.com/elapoauwyahareswa-hub/CAXAMCP/releases
VersionInfoVersion={#ReleaseVersion}.0
DefaultDirName={autopf}\CAXAMCP
DefaultGroupName=CAXAMCP
PrivilegesRequired=admin
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
MinVersion=10.0
WizardStyle=modern
DisableWelcomePage=yes
DisableDirPage=yes
DisableProgramGroupPage=yes
DisableReadyPage=yes
CloseApplications=no
RestartApplications=no
Compression=lzma2/max
SolidCompression=yes
SetupLogging=no
OutputBaseFilename=CAXAMCP-{#ReleaseVersion}-Windows-x64-Setup
OutputDir=..\dist\setup
UninstallDisplayIcon={app}\CAXAMCP.exe
UninstallDisplayName=CAXAMCP {#ReleaseVersion} (x64)

[Files]
Source: "..\dist\CAXAMCP\*"; DestDir: "{app}"; Flags: ignoreversion recursesubdirs createallsubdirs
Source: "..\bridge\build\CaxaMcpBridge.dll"; DestDir: "{app}\bridge"; Flags: ignoreversion
Source: "..\bridge\CaxaMcpBridge.info"; DestDir: "{code:ModulesDir}"; Flags: onlyifdoesntexist
Source: "..\build\release\licenses\*.txt"; DestDir: "{app}\licenses"; Flags: ignoreversion
Source: "使用说明.txt"; DestDir: "{app}"; Flags: ignoreversion; AfterInstall: SaveHostPath

[Registry]
Root: HKLM64; Subkey: "Software\Classes\CLSID\{{A7B8C9D0-1234-4F56-9A7B-8C9D0E1F2026}"; ValueType: string; ValueData: "CAXAMCP Bridge"; Flags: uninsdeletevalue uninsdeletekeyifempty
Root: HKLM64; Subkey: "Software\Classes\CLSID\{{A7B8C9D0-1234-4F56-9A7B-8C9D0E1F2026}\InprocServer32"; ValueType: string; ValueData: "{app}\bridge\CaxaMcpBridge.dll"; Flags: uninsdeletevalue uninsdeletekeyifempty
Root: HKLM64; Subkey: "Software\Classes\CLSID\{{A7B8C9D0-1234-4F56-9A7B-8C9D0E1F2026}\InprocServer32"; ValueType: string; ValueName: "ThreadingModel"; ValueData: "Apartment"; Flags: uninsdeletevalue uninsdeletekeyifempty

[Icons]
Name: "{group}\连接 WorkBuddy"; Filename: "{app}\CAXAMCP.exe"; Parameters: "--connect"; Flags: runminimized
Name: "{group}\检查连接"; Filename: "{app}\CAXAMCP.exe"; Parameters: "--check"; Flags: runminimized
Name: "{group}\移除 WorkBuddy 连接"; Filename: "{app}\CAXAMCP.exe"; Parameters: "--disconnect"; Flags: runminimized
Name: "{group}\使用说明"; Filename: "{app}\使用说明.txt"
Name: "{group}\卸载 CAXAMCP"; Filename: "{uninstallexe}"

[Run]
Filename: "{app}\CAXAMCP.exe"; Parameters: "--write-template"; Flags: runhidden waituntilterminated
Filename: "{app}\CAXAMCP.exe"; Parameters: "--connect"; Description: "为当前用户添加 WorkBuddy 连接器（保留已有同名配置）"; Flags: postinstall skipifsilent runasoriginaluser runminimized waituntilterminated

[UninstallRun]
Filename: "{app}\CAXAMCP.exe"; Parameters: "--disconnect --owned-only --quiet"; Flags: runhidden waituntilterminated skipifdoesntexist; RunOnceId: "CAXAMCP_RemoveConnector"

[UninstallDelete]
Type: files; Name: "{app}\caxa-dir.txt"
Type: files; Name: "{app}\workbuddy.example.json"
Type: files; Name: "{app}\bridge\bridge.log"

[Messages]
SetupWindowTitle=安装 %1
ButtonNext=下一步(&N) >
ButtonBack=< 上一步(&B)
ButtonInstall=安装(&I)
ButtonFinish=完成(&F)
ButtonCancel=取消
ButtonOK=确定
ButtonYes=是(&Y)
ButtonNo=否(&N)
ButtonBrowse=浏览(&B)...
ButtonWizardBrowse=浏览(&B)...
BrowseDialogTitle=选择目录
BrowseDialogLabel=请选择 CAXA CAPP 2026 的安装根目录。
ClickNext=请核对目录后继续安装。
WizardInstalling=正在安装
InstallingLabel=正在部署 [name]，请稍候。
StatusCreateDirs=正在创建目录…
StatusExtractFiles=正在解压文件…
StatusCreateIcons=正在创建快捷方式…
StatusCreateRegistryEntries=正在注册桥接组件…
StatusSavingUninstall=正在保存卸载信息…
StatusRunProgram=正在生成本机配置…
FinishedHeadingLabel=[name] 安装完成
FinishedLabel=启动 CAXA 并打开一份空白 CXP 文档，然后重启 WorkBuddy。可从开始菜单中的 CAXAMCP 运行“检查连接”。
ClickFinish=单击“完成”退出安装程序。
ExitSetupTitle=退出安装
ExitSetupMessage=安装尚未完成，确定退出吗？
UninstallAppFullTitle=卸载 %1
ConfirmUninstall=请先关闭 CAXA 和 WorkBuddy。确认卸载 %1 吗？
UninstallStatusLabel=正在移除 %1，请稍候。
UninstalledAll=已卸载 %1。

[Code]
var
  RootPage: TInputDirWizardPage;

function ValidRoot(Root: string): Boolean;
begin
  Result := FileExists(AddBackslash(Root) + 'bin\CDRAFT_P.exe') and
            FileExists(AddBackslash(Root) + 'bin\CappService.dll') and
            DirExists(AddBackslash(Root) + 'Modules');
end;

function ModulesDir(Param: string): string;
begin
  Result := AddBackslash(RootPage.Values[0]) + 'Modules';
end;

procedure InitializeWizard();
var
  Root, OldBridge, Note: string;
begin
  if not RegQueryStringValue(HKLM64, 'SOFTWARE\CAXA\CAXA CAPP\26.0', 'InstallDir', Root) then
    Root := ExpandConstant('{pf64}\CAXA\CAXA CAPP\2026');
  Root := ExpandConstant('{param:CAXADIR|' + Root + '}');
  Note := '请先保存文档并关闭 CAXA 与 WorkBuddy。' + #13#10 +
          '将安装 42 个通用工具、运行环境和桥接插件。无需另装 Python 或编译器。' + #13#10 +
          '下方请选择包含 bin 和 Modules 的 CAXA 目录。';
  if RegQueryStringValue(HKCU64, '{#ClassRoot}\InprocServer32', '', OldBridge) then
    Note := Note + #13#10 + '检测到用户级桥接注册，优先级更高。建议先退出并卸载旧版。';
  RootPage := CreateInputDirPage(wpWelcome, 'CAXAMCP  {#ReleaseVersion}   /   Windows x64',
    '确认 CAXA CAPP 2026 安装位置', Note, False, '');
  RootPage.Add('CAXA CAPP 2026 根目录');
  RootPage.Values[0] := Root;
end;

function PrepareToInstall(var NeedsRestart: Boolean): string;
var
  Prev: string;
begin
  Result := '';
  if not ValidRoot(RootPage.Values[0]) then
    Result := '未找到 CAXA CAPP 2026。请返回并选择包含 bin\CDRAFT_P.exe、bin\CappService.dll 和 Modules 的目录。'
  else if RegQueryStringValue(HKLM64, '{#ClassRoot}\InprocServer32', '', Prev) and
          (CompareText(Prev, ExpandConstant('{app}\bridge\CaxaMcpBridge.dll')) <> 0) then
    Result := '已有其他系统级桥接插件，请先卸载旧版本。';
end;

procedure SaveHostPath();
begin
  if not SaveStringToFile(ExpandConstant('{app}\caxa-dir.txt'), UTF8Encode(RootPage.Values[0]), False) then
      RaiseException('写入 CAXA 路径失败。');
end;
