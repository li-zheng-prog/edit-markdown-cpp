# 更新日志

本项目的所有重要变更都会记录在此文件中。格式参考 [Keep a Changelog](https://keepachangelog.com/zh-CN/1.1.0/)，版本号遵循 [语义化版本](https://semver.org/lang/zh-CN/)。

## [1.0.0] - 2026-11-27

### 新增

- 应用正式定名为 **Edit Markdown**，发布 `1.0.0` 版本。
- 「另存为」对话框新增 **PDF 文档 (`*.pdf`)** 导出选项，采用 A4 竖向浅色白底打印排版与智能分页（优先 Direct2D 矢量 PDF 导出，内置无依赖高分辨率 PDF 1.4 回退）。
- 按 Google Pixel UI（Material You / Material 3 Expressive）风格打造一体化无边框桌面界面与动态配色引擎。
- Pixel 风格设置页，设置项持久化到 `HKCU\Software\Edit Markdown`（兼容迁移旧配置）。
- 基于 Scintilla 的源码编辑区和基于 MD4C + Direct2D / DirectWrite 的实时预览，支持同步滚动、LaTeX 公式、思维导图与流程图。
- UTF-8/BOM 原子读写，支持命令行打开和拖拽打开 `.md` 文件。
- NSIS 安装程序脚本。

### 优化与修复

- 文档存在未保存改动时，侧栏「保存」按钮不再显示高饱和强调色底纹。
- 修复关闭未保存文档确认弹窗周围出现浅色/白色非客户区边框的问题。
