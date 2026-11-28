# Edit Markdown · Google Pixel UI 轻量级 Windows Markdown 编辑器

Edit Markdown 是一款基于原生 Win32 API、Direct2D/DirectWrite 与 GDI+ 抗锯齿绘图构建的轻量级 C++17 Markdown 编辑器，面向 64 位 Windows 10 / Windows 11。v1.0.0 采用 **Google Pixel UI（Material You / Material 3 Expressive）** 视觉风格，兼具静态编译单文件零依赖优势与细腻的 Material You 桌面写作体验。

## 功能特性

- **Google Pixel UI（Material You）视觉体系**：
  - **OKLCH 感知色阶引擎**：由种子色自动生成完整 Material 3 色调层级（`Surface Container` 多层级表面、`Primary/Secondary/Tertiary Container`、状态叠加层与语法配色）。
  - **无边框一体化 Pixel 顶栏**：保留 Windows 11 原生圆角、阴影与窗口贴靠，融合文档状态胶囊、视图切换分段按钮、主次操作胶囊及圆形窗口控制按钮。
  - **Pixel Tablet 风格左侧导航栏**：顶部 56dp 圆角方形 FAB（新建文档）、胶囊激活指示器（编辑 / 设置）与左下角一键深浅色切换。
  - **圆角色调双栏卡片与拖拽分栏**：Markdown 源码与实时预览分别置于 22dp 大圆角色调卡片中，支持顶部「源码 / 双栏 / 预览」一键切换及拖拽中间胶囊手柄调整分栏比例（双击恢复 50/50）。
  - **Pixel 风格设置页与组件**：内置 Material 3 分段按钮、Android Pixel 风格 3 分区圆形动态取色盘（跟随 Windows 系统强调色 + 6 套 Pixel 经典色板）、字号步进器与带勾选态的 Material 3 Expressive Switch。
  - **自绘 Pixel 模态弹窗与 Snackbar 轻提示**：未保存更改确认弹窗与保存/主题/开关切换反馈均统一采用 Material 3 视觉语言。
- **高效编辑与实时排版**：
  - 静态编译 Scintilla 源码区（行号、语法高亮、可调字号、自动换行、快捷键格式化）。
  - MD4C + Windows RichEdit (`Msftedit.dll`) 实时双栏排版预览与双向按比例同步滚动。
  - 独立「保存」（`Ctrl+S`）与「另存为」（`Ctrl+Shift+S`，支持 Markdown / PDF / 纯文本导出）操作，支持 UTF-8/BOM 原子读写、命令行打开及窗口拖拽打开 `.md` 文件。
  - 设置项自动持久化至当前用户注册表（`HKCU\Software\Edit Markdown`，首次启动自动兼容迁移旧 `HKCU\Software\Moying` 设置）。

## 系统要求

- **操作系统**：Windows 10 (64 位，版本 1809+) 或 Windows 11 (64 位)
- **架构**：x64 (`amd64`)

## 技术栈与第三方依赖

| 组件 | 用途 | 许可证 |
| --- | --- | --- |
| 原生 Win32 / GDI+ / DWM / UxTheme / RichEdit | 无边框顶栏、抗锯齿 Pixel UI 绘制、系统主题与预览 | Windows 系统组件 |
| [Scintilla](third_party/scintilla/) | 源码编辑区、行号与语法样式 | Scintilla License（见 `third_party/scintilla/License.txt`） |
| [MD4C](third_party/md4c/) | CommonMark / GFM Markdown 解析 | MIT License（见 `third_party/md4c/LICENSE.md`） |

## 从源码构建

### 构建工具要求

- CMake 3.21+
- Ninja（或 MSVC / Visual Studio 2022+）
- MinGW-w64 x64 (GCC / `windres.exe`) 或 MSVC x64 工具链
- NSIS 3.x (`makensis.exe`，用于打包 Windows 安装程序)

### 配置与编译（MinGW + Ninja）

```powershell
cmake -S . -B build-release -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build-release -j 8
```

> 若在部分 MinGW 版本下因中文路径导致 `windres.exe` 报错，可将 `-B` 构建目录改为纯英文路径（例如 `C:\edit-markdown-build`）。

### 运行测试

```powershell
ctest --test-dir build-release --output-on-failure
```

## 打包安装程序（NSIS）

```powershell
New-Item -ItemType Directory -Force -Path ".\dist" | Out-Null
makensis /V4 /INPUTCHARSET UTF8 /DEXE_PATH="$PWD\build-release\EditMarkdown.exe" /DOUT_FILE="..\dist\EditMarkdown-1.0.0-win64-setup.exe" "installer\Moying.nsi"
```

输出安装包位于 `dist\EditMarkdown-1.0.0-win64-setup.exe`。`dist/` 已被 `.gitignore` 排除，安装包请通过 GitHub Releases 发布。

## 项目结构

```text
├── .gitattributes
├── .gitignore
├── CHANGELOG.md
├── CMakeLists.txt
├── README.md
├── installer/
│   └── Moying.nsi          # NSIS 安装程序脚本
├── src/
│   ├── theme.h / .cpp      # Material You OKLCH 动态配色引擎与设置持久化
│   ├── pixel_draw.h / .cpp # GDI+ 抗锯齿 Pixel UI 组件库与 Material 矢量图标
│   ├── pixel_dialog.h/.cpp # Pixel 风格自绘模态弹窗
│   ├── app.h / app.cpp     # 无边框顶栏、导航栏、双栏卡片、设置页与主控逻辑
│   ├── document.h / .cpp   # UTF-8/BOM 文件原子读写
│   ├── markdown.h / .cpp   # Markdown 高亮与 RTF 预览生成
│   ├── Moying.ico          # Pixel 风格多分辨率应用图标
│   ├── Moying.manifest     # PerMonitorV2 DPI 与 CommonControls v6 清单
│   └── Moying.rc           # 资源清单、图标与版本信息
├── tests/
│   └── core.cpp            # 高亮、RTF 渲染、Material You 配色与文档读写测试
└── third_party/
    ├── md4c/               # MD4C 源码与 MIT 许可证
    └── scintilla/          # Scintilla 源码与许可证
```

## 第三方许可证

- **Scintilla**: Copyright 1998-2021 by Neil Hodgson，详见 [`third_party/scintilla/License.txt`](third_party/scintilla/License.txt)。
- **MD4C**: Copyright © 2016-2024 Martin Mitáš，MIT 许可证，详见 [`third_party/md4c/LICENSE.md`](third_party/md4c/LICENSE.md)。
