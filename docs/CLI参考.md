# CLI 参考（`xrkit_cli.exe`）

本页列出常用动作。完整参数以程序自身为准：

```bat
xrkit_cli --help
xrkit_cli --help <动作>
xrkit_cli --actions
```

## 通用约定

- 退出码：`0` 成功；`1` 失败；`3` 未执行（参数错误、写盘保护或等待确认）。
- 路径含空格或非 ASCII 字符时加引号；优先使用绝对路径。
- 编码名使用标准名称；不确定时用 `auto`。
- `--only` 清单每行一个包内路径，使用 `/` 分隔，区分大小写。

## 资源查看与解包

```bat
xrkit_cli --dump <包文件> [DB格式]
```

列出 DB 或 SquashFS 条目；只读。格式省略时自动判断。

## 快照与追更

```bat
xrkit_cli --snapshot <根目录> <out.json>
xrkit_cli --diff-snapshot <旧.json> <新.json>
xrkit_cli --track <baseline_dir> <current_dir> <out_dir> [--baseline old.json] [--rehash]
```

- `--snapshot` 生成文件级 manifest。
- `--diff-snapshot` 比较两个 manifest。
- `--track` 做文件级预筛，并对 XML 做条目级文本比较。

## XML 对比

```bat
xrkit_cli --xml-compare-dirs <目录A> <目录B> [--mode stats|text]
```

- 默认 `stats`：比较 ID 数量和文件数。
- `text`：比较文本内容。

## 提取文本

```bat
xrkit_cli --extract-text <源目录> <输出目录> [--prefix p] [--id-prefix p] [--lang rus] [--clean]
```

源目录可以是 `scripts`、`gameplay`，也可以是游戏根或 addons 根。输出保留相对目录结构，文本表写入 `configs/text/<lang>/`。

```bat
xrkit_cli --extract-pack <源根> <输出根> [--no-language-pack] [--no-rewritten]
```

按脚本和配置分支提取，并合并文本表。

## 语言包扫描

```bat
xrkit_cli --langpack-scan <语言包或目录>
```

识别语言目录、字体配置和资源；不修改文件。

## 生成汉化包

```bat
xrkit_cli --font-pack ^
  --ref <参照包|builtin> ^
  --text-root <译文根|包根> ^
  --out <输出目录> ^
  [--font <TTF>] [--font-weight 700] ^
  [--game SoC|ClS|CoP] [--langs chs] ^
  [--on-missing fail|warn] ^
  [--patch-offsets 3,-1] ^
  [--jsgme --jsgme-name <名称>]
```

- `--ref builtin` 只支持 SoC、ClS、CoP；IX-Ray 需要参照包。
- `--text-root` 可指向包根、`gamedata` 根、文本目录或语言目录。
- `--font` 省略时自动寻找可用的中文字体。
- `--patch-offsets` 生成字号补丁；启用 JSGME 后补丁目录为 `MODS\字号补丁 字号+N\`。
- `--jsgme-name` 是基础 MOD 名称，工具不会自动添加序号。

IX-Ray 的字号补丁：

```bat
xrkit_cli --font-size-patch <参照包> <offset> <输出目录>
```

只修改 `fonts.ltx` 中的字号，不重新生成 TTF。

## 版本与打包

```bat
xrkit_cli --version
xrkit_cli --write-version <版本> <标记> <序号>
xrkit_cli --build-package <version.json> <版本> <标记> <序号> [--prebuilt]
xrkit_cli --exe-version <exe>
xrkit_cli --sha256 <文件>
```

## 自查与插件诊断

```bat
xrkit_cli --python-host
xrkit_cli --py-plugins <目录>
xrkit_cli --py-plugin-call <目录> [JSON]
xrkit_cli --ui-facade
```

`xrkit_smoke.exe` 是独立自检程序，不是 CLI 动作，也不随发布包提供。
