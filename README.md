# Edit Markdown

Edit Markdown is a lightweight native Markdown editor for 64-bit Windows 10 and 11. It is written in C++17 and uses Win32, Direct2D, DirectWrite, and GDI+. Version 1.0.0 introduces a Google Pixel–inspired interface based on Material You and Material 3 Expressive. The portable build runs as a single executable without a separate runtime installation.

## Download

Get the Windows x64 installer or portable ZIP from [GitHub Releases](https://github.com/li-zheng-prog/edit-markdown-cpp/releases). Extract the portable ZIP and run `EditMarkdown.exe` to use the editor without installing it.

## Features

### Interface and appearance

- **Dynamic Material You colors.** An OKLCH tonal palette generator derives surface, primary, secondary, and tertiary colors, state overlays, and syntax colors from a seed color.
- **Integrated title bar.** A frameless title bar combines a document status indicator, a segmented view switcher, action buttons, and circular window controls. It retains native Windows 11 rounded corners, shadows, and window snapping.
- **Pixel Tablet–inspired sidebar.** A 56 dp rounded New Document button, pill-shaped selection indicators for Editor and Settings, and a one-click light/dark toggle keep common actions within reach.
- **Adjustable split view.** The source editor and live preview sit in separate cards with 22 dp rounded corners. Switch between Source, Split, and Preview, drag the divider to resize the panes, or double-click it to restore a 50/50 split.
- **Settings and feedback.** The settings page includes a three-segment color picker with the Windows accent color and six Pixel-inspired palettes, a font-size stepper, and Material 3 Expressive switches. Custom dialogs confirm unsaved changes, and snackbars acknowledge saves and settings changes.

### Editing and preview

- **Scintilla source editor** with line numbers, syntax highlighting, adjustable text size, word wrap, and formatting shortcuts.
- **Live MD4C preview** with bidirectional proportional scrolling, LaTeX math, mind maps, and flowcharts.
- **Save and export.** Use `Ctrl+S` to save, or `Ctrl+Shift+S` to save as Markdown, PDF, or plain text.
- **UTF-8 support.** The editor reads UTF-8 with or without a byte-order mark and writes files atomically. Open a `.md` file from the command line or drag it onto the window.
- **Persistent settings.** Preferences are stored under `HKCU\Software\Edit Markdown`. On first launch, the editor can migrate settings from `HKCU\Software\Moying`.

## System requirements

- 64-bit Windows 10, version 1809 or later, or Windows 11
- x64 (`amd64`) processor

## Technology and dependencies

| Component | Role | License |
| --- | --- | --- |
| Win32, Direct2D, DirectWrite, GDI+, DWM, and UxTheme | Native windowing, rendering, and system integration | Windows system components |
| [Scintilla](third_party/scintilla/) | Source editing, line numbers, and styling | [Scintilla License](third_party/scintilla/License.txt) |
| [MD4C](third_party/md4c/) | CommonMark and GFM parsing | [MIT License](third_party/md4c/LICENSE.md) |

## Build from source

### Prerequisites

- CMake 3.21 or newer
- Ninja and an x64 MinGW-w64 toolchain with GCC and `windres.exe`, or Visual Studio 2022 or newer with the x64 MSVC toolchain
- NSIS 3.x with `makensis.exe` on `PATH` if you want to build the installer

### Configure and build with MinGW and Ninja

```powershell
cmake -S . -B build-release -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build-release --parallel 8
```

If `windres.exe` fails on a path containing non-ASCII characters, place the source and build directories under an ASCII-only path such as `C:\edit-markdown` and rerun the build commands.

### Run the tests

```powershell
ctest --test-dir build-release --output-on-failure
```

### Build the NSIS installer

Run the following from the repository root after compiling the editor.

```powershell
New-Item -ItemType Directory -Force -Path '.\dist' | Out-Null
makensis /V4 /INPUTCHARSET UTF8 "/DEXE_PATH=$PWD\build-release\EditMarkdown.exe" /DOUT_FILE=..\dist\EditMarkdown-1.0.0-win64-setup.exe installer\Moying.nsi
```

The installer is written to `dist\EditMarkdown-1.0.0-win64-setup.exe`.

## Project layout

```text
├── CHANGELOG.md               # Release history
├── CMakeLists.txt             # Build and test configuration
├── LICENSE                    # GNU General Public License v3.0
├── README.md                  # Project documentation
├── dist/                      # Windows builds
├── icon/                      # Icon assets and generation script
├── installer/
│   └── Moying.nsi             # NSIS installer script
├── src/
│   ├── app.h, app.cpp         # Main window, editor, and settings
│   ├── document.h, document.cpp # UTF-8 file handling and atomic saves
│   ├── markdown.h, markdown.cpp # Markdown parsing and preview helpers
│   ├── preview_view.h, preview_view.cpp # Direct2D and DirectWrite preview
│   ├── theme.h, theme.cpp     # Material You palettes and persisted settings
│   ├── pixel_draw.h, pixel_draw.cpp # GDI+ controls and vector icons
│   ├── pixel_dialog.h, pixel_dialog.cpp # Custom dialogs
│   ├── Moying.ico             # Application icon
│   ├── Moying.manifest        # Per-Monitor V2 DPI and Common Controls v6
│   └── Moying.rc              # Windows resources and version information
├── tests/
│   └── core.cpp               # Core editor and file-handling tests
└── third_party/
    ├── md4c/                  # MD4C source and MIT license
    └── scintilla/             # Scintilla source and license
```

## License

Edit Markdown is licensed under the GNU General Public License version 3 only (`GPL-3.0-only`). See [LICENSE](LICENSE) for the full text.

- **Scintilla** is copyright 1998–2021 by Neil Hodgson. See the [Scintilla License](third_party/scintilla/License.txt).
- **MD4C** is copyright 2016–2024 by Martin Mitáš and distributed under the [MIT License](third_party/md4c/LICENSE.md).
