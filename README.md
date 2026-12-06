# STALKER 汉化工具集 2.0（xrkit）

面向 X-Ray 引擎（SoC / Clear Sky / CoP / IX-Ray）的资源查看、解包、文本提取与汉化包生成工具。

- 当前源码版本：`2.0.0.531（BETA.274）`；以 `xrkit_cli --version` 为准
- 运行环境：Windows 10/11 x64；发行包自带 Qt6 与 Python 3.14，不需要系统 Python
- 只写你选择的输出目录、`logs\` 和工具自己的 `xrkit_user.ltx`；不会安装或修改游戏文件
- 俄语界面：`xrkit_app.exe --lang ru`，或使用俄语 Windows；文档见 `docs/ru/README.md`

## 一、能力

| 能力 | 入口 | 说明 |
|---|---|---|
| 读取/写入 DB 与 SquashFS | 文件系统页 / `xrkit_cli --dump` | 解包、查看条目、打包；检查长路径与链接 |
| 编码检测与批量转换 | 编码转换页 | 支持 cp1251、cp1252、GB18030、Big5、Shift-JIS、EUC-KR、UTF-16/32；带扫描台账与备份恢复 |
| 文本提取 | 文本工具页 / `xrkit_cli --extract-text` | 从脚本、配置和 `.ltx` 提取；可指定游戏根或 addons 根，保留相对目录树 |
| XML 校对 | 文本工具页 | 目录 A/B 比对、文本差异、CSV/XLSX 导出、复制差异 ID |
| 视频转 OGM | 视频转换页 | 按参考 OGM 的参数转换；使用包内 ffmpeg |
| 汉化包生成 | 汉化包生成页 / `xrkit_cli --font-pack` | 字库、字号补丁、JSGME 目录、IX-Ray 矢量字库 |
| 插件扩展 | `plugins\` | Python 插件可注册页面、菜单、命令、比较模式、解密器和包格式 |

## 二、安装与启动

1. 把发行包解压到任意目录，建议使用较短路径。
2. 双击 `xrkit_app.exe`；命令行使用 `xrkit_cli.exe`。
3. 设置保存在程序目录的 `xrkit_user.ltx`；删除该文件即可恢复默认。
4. 运行日志在 `logs\log_*.txt`；反馈问题时请附上对应日志。

```text
xrkit_app.exe             图形界面
xrkit_cli.exe             命令行
xrkit_plugin_manager.exe  插件管理器
xrkit_updater.exe         更新器（独立进程）
xrkit_smoke.exe           开发/门禁用离屏自检；不随发布包发放
plugins\                  插件目录；顶层为空表示只有内置页面
```

CLI 退出码：

```text
0 = 成功
1 = 失败
3 = 未执行（用法错误、写盘守卫或等待确认；请读理由行）
```

## 三、常用流程

### 解包

1. 「文件系统」→「解包」。
2. 用「加包」选择 `.db0`、`.db1`、`.xdb`、`.sqfs`，或把包/目录拖入窗口。
3. 「加载选中」后查看包内条目。
4. 勾选条目或整棵子树。
5. 确认「解包到」；默认是来源所在目录。
6. 执行「解包选中」或「批量解包」。

### 编码转换

1. 选择源路径、目标编码和扩展名。
2. 按需启用递归、备份和排除规则；指定输出目录时备份自动关闭。
3. 开始后查看扫描台账。
4. 自动判定不确定时会要求确认。
5. 出错后可恢复 `源目录\backup\*.bak`。

### 生成汉化包

```bat
xrkit_cli.exe --font-pack ^
  --ref builtin ^
  --text-root "<译文目录>" ^
  --out "<输出目录>" ^
  --langs chs ^
  --jsgme --jsgme-name "<MOD 名>" ^
  --patch-offsets 7
```

- `--text-root` 可指向包根、`gamedata` 根或文本目录。
- 省略 `--font` 时自动寻找可用中文字体。
- `--ref <目录>` 根据参照包的字体与配置选择生成方式；证据不足时会要求显式指定 writer。
- 字号补丁在 JSGME 目录中命名为 `字号补丁 字号+x`；基础 MOD 名称完全由 `--jsgme-name` 决定，不会自动添加序号。

### 更新

- 更新检查与下载在后台进行，状态显示在界面底部。
- 下载完成后询问是否重启安装。
- 文件替换由 `xrkit_updater.exe` 执行；失败会回滚。
- 可在「工具」菜单关闭检测更新或联网功能，也可给启动器加 --no-auto-update 参数关闭自动检查。

## 四、已知边界

- 路径超过 260 字符时，仍受 Windows `EnableLongPaths` 设置限制。
- 插件与宿主同进程；插件崩溃或死循环会影响宿主。长任务应放在 `task_run` worker 中。
- 生成汉化包时不要把输出目录直接指向游戏根目录。
- 部分脚本中的文本可能因注释处理被跳过；详见 `docs/已知问题与边界.md`。

## 五、构建

```bat
scripts\build.ps1                          :: CLI + 引擎
scripts\build.ps1 -Preset msvc-shell       :: GUI + xrkit_smoke
```

构建依赖与打包流程见 `docs/构建与发版.md`。

## 六、文档

| 文档 | 内容 |
|---|---|
| `docs/用户手册.md` | 界面操作说明 |
| `docs/CLI参考.md` | 命令行动作与参数 |
| `docs/插件开发.md` | Python 插件 API 与线程规则 |
| `docs/构建与发版.md` | 构建、打包、版本与发布 |
| `docs/内部契约.md` | 维护者约定 |
| `docs/已知问题与边界.md` | 用户可见限制与处理方式 |
| `docs/路线图.md` | 后续计划 |
| `docs/ru/README.md` | 俄语文档索引 |
