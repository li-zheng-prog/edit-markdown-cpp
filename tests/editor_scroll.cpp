// ============================================================================
// @file    tests/editor_scroll.cpp
// @module  tests.editor_scroll
// @layer   Test
// @brief   Regression test suite verifying Scintilla ContractionState preservation across
//          SCI_CREATEDOCUMENT / SCI_CREATELOADER and exact scroll/selection preservation
//          across new-file creation, tab switching, margin-width changes, and temp doc swaps.
// @deps    Scintilla, Win32 (User32/GDI), C++17 STL
// ============================================================================

#include <windows.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <stdexcept>
#include <string>
#include <vector>
#include "ILoader.h"
#include "Scintilla.h"

namespace {

constexpr UINT SCI_WIN_SET_EXTERNAL_SCROLL_PUMP = WM_APP + 0x204;
constexpr UINT SCI_WIN_STEP_SMOOTH_SCROLL = WM_APP + 0x205;
constexpr UINT SCI_WIN_CANCEL_SMOOTH_SCROLL = WM_APP + 0x209;
constexpr UINT WM_APP_EDITOR_SCROLL_WAKE = WM_APP + 21;

struct RequireFailure : std::runtime_error {
    using std::runtime_error::runtime_error;
};

void requireCheck(bool cond, const char* expr, int line) {
    if (!cond) {
        throw RequireFailure(
            std::string("Test assertion failed at tests/editor_scroll.cpp:") +
            std::to_string(line) + ": " + expr);
    }
}

#define REQUIRE(expr) requireCheck(static_cast<bool>(expr), #expr, __LINE__)

struct EditorHarness {
    HWND host = nullptr;
    HWND editor = nullptr;
    bool wordWrap = true;
    bool smoothActive = false;
    int smoothWakeCount = 0;
    int lastM0 = -1;
    int lastM1 = -1;
    int lastML = -1;
    int lastMR = -1;

    LRESULT sci(UINT msg, WPARAM w = 0, LPARAM l = 0) const {
        return SendMessageW(editor, msg, w, l);
    }

    double editorDocLineAtScrollPx(int scrollPx) const {
        if (scrollPx <= 0) return 0.0;
        const int lineH = std::max(1, static_cast<int>(sci(SCI_TEXTHEIGHT, 0, 0)));
        const double visFloat = static_cast<double>(scrollPx) / static_cast<double>(lineH);
        const int topVis = static_cast<int>(std::floor(visFloat));
        const int docLine = static_cast<int>(sci(SCI_DOCLINEFROMVISIBLE, static_cast<WPARAM>(topVis), 0));
        const int firstVis = static_cast<int>(sci(SCI_VISIBLEFROMDOCLINE, static_cast<WPARAM>(docLine), 0));
        const int wrapCnt = std::max(1, static_cast<int>(sci(SCI_WRAPCOUNT, static_cast<WPARAM>(docLine), 0)));
        const double frac = std::clamp(
            (static_cast<double>(topVis - firstVis) + (visFloat - static_cast<double>(topVis))) /
                static_cast<double>(wrapCnt),
            0.0, 1.0);
        return static_cast<double>(docLine) + frac;
    }

    int editorScrollPxForDocLine(double targetDocLine) const {
        if (!std::isfinite(targetDocLine) || targetDocLine <= 0.0) return 0;
        const int totalLines = std::max(1, static_cast<int>(sci(SCI_GETLINECOUNT, 0, 0)));
        const double clampedLine = std::clamp(targetDocLine, 0.0, static_cast<double>(totalLines));
        const int lineIdx = std::clamp(static_cast<int>(std::floor(clampedLine)), 0, totalLines - 1);
        const double frac = std::clamp(clampedLine - static_cast<double>(lineIdx), 0.0, 1.0);
        if (wordWrap) {
            sci(SCI_ENSUREVISIBLE, static_cast<WPARAM>(lineIdx), 0);
        }
        const int firstVis = static_cast<int>(sci(SCI_VISIBLEFROMDOCLINE, static_cast<WPARAM>(lineIdx), 0));
        const int wrapCnt = std::max(1, static_cast<int>(sci(SCI_WRAPCOUNT, static_cast<WPARAM>(lineIdx), 0)));
        const int lineH = std::max(1, static_cast<int>(sci(SCI_TEXTHEIGHT, 0, 0)));
        const int maxPx = std::max(0, static_cast<int>(sci(SCI_GETVSCROLLPIXELMAX, 0, 0)));
        const auto targetPx = static_cast<int>(std::llround(
            (static_cast<double>(firstVis) + frac * static_cast<double>(wrapCnt)) * static_cast<double>(lineH)));
        return std::clamp(targetPx, 0, maxPx);
    }

    void updateEditorMargins() {
        const int lines = static_cast<int>(sci(SCI_GETLINECOUNT, 0, 0));
        int digits = 1;
        for (int n = lines; n >= 10; n /= 10) ++digits;
        digits = std::max(3, digits);
        const std::string sample(static_cast<size_t>(digits) + 1u, '9');
        const int lineNumW = static_cast<int>(
            sci(SCI_TEXTWIDTH, STYLE_LINENUMBER, reinterpret_cast<LPARAM>(sample.c_str()))) + 16;
        const int gapAfterNum = 12;
        const int rightMarginW = 6;
        const int padLeftMargin0 = 0;
        if (padLeftMargin0 != lastM0) { lastM0 = padLeftMargin0; sci(SCI_SETMARGINWIDTHN, 0, padLeftMargin0); }
        if (lineNumW != lastM1) { lastM1 = lineNumW; sci(SCI_SETMARGINWIDTHN, 1, lineNumW); }
        if (gapAfterNum != lastML) { lastML = gapAfterNum; sci(SCI_SETMARGINLEFT, 0, gapAfterNum); }
        if (rightMarginW != lastMR) { lastMR = rightMarginW; sci(SCI_SETMARGINRIGHT, 0, rightMarginW); }
    }

    void restoreSelectionAndScroll(
        intptr_t anchorPos,
        intptr_t caretPos,
        double topDocLine,
        int xOffset) {
        const auto docLen = static_cast<intptr_t>(std::max<LRESULT>(0, sci(SCI_GETTEXTLENGTH, 0, 0)));
        const auto clampedCaret = std::clamp(caretPos, intptr_t{0}, docLen);
        const auto clampedAnchor = std::clamp(anchorPos, intptr_t{0}, docLen);
        sci(SCI_SETEMPTYSELECTION, static_cast<WPARAM>(clampedCaret), 0);
        if (clampedAnchor != clampedCaret) {
            sci(SCI_SETANCHOR, static_cast<WPARAM>(clampedAnchor), 0);
        }
        const int restorePx = editorScrollPxForDocLine(topDocLine);
        sci(SCI_SETVSCROLLPIXELPOS, static_cast<WPARAM>(restorePx), 0);
        sci(SCI_SETXOFFSET, static_cast<WPARAM>(std::max(0, xOffset)), 0);
    }

    void pump(int ms = 80) {
        const DWORD start = GetTickCount();
        MSG msg{};
        while (GetTickCount() - start < static_cast<DWORD>(ms)) {
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
            if (smoothActive) {
                LARGE_INTEGER now{};
                QueryPerformanceCounter(&now);
                if (sci(SCI_WIN_STEP_SMOOTH_SCROLL, static_cast<WPARAM>(now.QuadPart), 0) == 0) {
                    smoothActive = false;
                }
            }
            Sleep(2);
        }
    }

    static LRESULT CALLBACK wndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
        auto* self = reinterpret_cast<EditorHarness*>(GetWindowLongPtrW(h, GWLP_USERDATA));
        if (m == WM_NCCREATE) {
            self = static_cast<EditorHarness*>(reinterpret_cast<CREATESTRUCTW*>(l)->lpCreateParams);
            SetWindowLongPtrW(h, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        }
        if (self && m == WM_APP_EDITOR_SCROLL_WAKE) {
            self->smoothActive = (w != 0);
            if (w != 0) ++self->smoothWakeCount;
            return 0;
        }
        return DefWindowProcW(h, m, w, l);
    }
};

std::string buildWrappedMarkdown(int sections) {
    std::string out;
    out.reserve(static_cast<size_t>(sections) * 260u);
    for (int i = 0; i < sections; ++i) {
        out += "## Heading " + std::to_string(i) + "\n";
        out += "Long Markdown paragraph number " + std::to_string(i) +
               " with enough words to wrap across multiple visual lines inside a narrow Scintilla viewport "
               "so that document lines and visual display lines diverge significantly when word wrap is enabled.\n\n";
    }
    return out;
}

} // namespace

int main() try {
    HINSTANCE inst = GetModuleHandleW(nullptr);
    REQUIRE(Scintilla_RegisterClasses(inst) != 0);

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = EditorHarness::wndProc;
    wc.hInstance = inst;
    wc.lpszClassName = L"MoyingEditorScrollTestHost";
    RegisterClassExW(&wc);

    EditorHarness h{};
    // Off-screen non-activating tool window so Scintilla wraps/paints realistically without stealing focus.
    h.host = CreateWindowExW(
        WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        wc.lpszClassName,
        L"MoyingEditorScrollTestHost",
        WS_POPUP | WS_VISIBLE,
        -20000, -20000, 660, 740,
        nullptr, nullptr, inst, &h);
    REQUIRE(h.host != nullptr);

    h.editor = CreateWindowExW(
        0, L"Scintilla", nullptr,
        WS_CHILD | WS_VISIBLE,
        0, 0, 620, 700,
        h.host, reinterpret_cast<HMENU>(1001), inst, nullptr);
    REQUIRE(h.editor != nullptr);

    struct CleanupGuard {
        EditorHarness* h = nullptr;
        std::vector<intptr_t> docs;
        ~CleanupGuard() {
            if (h && h->editor && IsWindow(h->editor)) {
                h->sci(SCI_SETDOCPOINTER, 0, 0);
                for (intptr_t d : docs) {
                    if (d != 0) h->sci(SCI_RELEASEDOCUMENT, 0, d);
                }
            }
            if (h && h->host && IsWindow(h->host)) {
                DestroyWindow(h->host);
            }
        }
    } guard{&h, {}};

    h.sci(SCI_WIN_SET_EXTERNAL_SCROLL_PUMP, 1, reinterpret_cast<LPARAM>(h.host));
    h.sci(SCI_SETTECHNOLOGY, SC_TECHNOLOGY_DIRECT_WRITE_1, 0);
    h.sci(SCI_SETBUFFEREDDRAW, 0, 0);
    h.sci(SCI_SETCODEPAGE, SC_CP_UTF8, 0);
    h.sci(SCI_SETMARGINTYPEN, 0, SC_MARGIN_BACK);
    h.sci(SCI_SETMARGINTYPEN, 1, SC_MARGIN_NUMBER);
    h.sci(SCI_SETVSCROLLBAR, 0, 0);
    h.sci(SCI_SETWRAPMODE, SC_WRAP_WORD, 0);
    h.sci(SCI_STYLESETSIZE, STYLE_DEFAULT, 12);
    h.sci(SCI_STYLECLEARALL, 0, 0);
    h.sci(SCI_SETEXTRAASCENT, 3, 0);
    h.sci(SCI_SETEXTRADESCENT, 3, 0);

    const intptr_t doc0 = static_cast<intptr_t>(h.sci(SCI_GETDOCPOINTER, 0, 0));
    REQUIRE(doc0 != 0);
    h.sci(SCI_ADDREFDOCUMENT, 0, doc0);
    guard.docs.push_back(doc0);

    // 450 sections -> 1,350 document lines (4-digit line numbers, triggering margin width changes vs 1-line new file).
    const std::string md = buildWrappedMarkdown(450);
    h.sci(SCI_SETUNDOCOLLECTION, 0, 0);
    h.sci(SCI_CLEARALL, 0, 0);
    h.sci(SCI_ADDTEXT, md.size(), reinterpret_cast<LPARAM>(md.data()));
    h.sci(SCI_GOTOPOS, 0, 0);
    h.sci(SCI_EMPTYUNDOBUFFER, 0, 0);
    h.sci(SCI_SETUNDOCOLLECTION, 1, 0);
    h.updateEditorMargins();
    h.sci(SCI_ENSUREVISIBLE, static_cast<WPARAM>(h.sci(SCI_GETLINECOUNT, 0, 0) - 1), 0);
    h.pump(80);

    // Confirm document actually wraps (display lines > document lines).
    const int totalDocLines = static_cast<int>(h.sci(SCI_GETLINECOUNT, 0, 0));
    const int totalVisLines = static_cast<int>(h.sci(SCI_VISIBLEFROMDOCLINE, static_cast<WPARAM>(totalDocLines - 1), 0));
    REQUIRE(totalDocLines >= 1000);
    REQUIRE(totalVisLines > totalDocLines + 400);

    // ------------------------------------------------------------------------
    // Regression 1: SCI_CREATEDOCUMENT and SCI_CREATELOADER must NOT clobber
    // the active document's ContractionState (wrap/display-line mapping).
    // ------------------------------------------------------------------------
    {
        const int testPx = 1234;
        h.sci(SCI_SETVSCROLLPIXELPOS, static_cast<WPARAM>(testPx), 0);
        h.pump(40);
        const int beforePx = static_cast<int>(h.sci(SCI_GETVSCROLLPIXELPOS, 0, 0));
        const int beforeFv = static_cast<int>(h.sci(SCI_GETFIRSTVISIBLELINE, 0, 0));
        const int beforeMaxPx = static_cast<int>(h.sci(SCI_GETVSCROLLPIXELMAX, 0, 0));
        const int beforeDocLine = static_cast<int>(h.sci(SCI_DOCLINEFROMVISIBLE, static_cast<WPARAM>(beforeFv), 0));
        const int beforeVisFromDoc = static_cast<int>(h.sci(SCI_VISIBLEFROMDOCLINE, static_cast<WPARAM>(beforeDocLine), 0));
        const double beforeFracLine = h.editorDocLineAtScrollPx(beforePx);
        REQUIRE(beforeFv > beforeDocLine); // Wrapped lines exist above viewport.

        const intptr_t detachedDoc = static_cast<intptr_t>(h.sci(SCI_CREATEDOCUMENT, 0, SC_DOCUMENTOPTION_DEFAULT));
        REQUIRE(detachedDoc != 0);
        REQUIRE(static_cast<int>(h.sci(SCI_GETVSCROLLPIXELPOS, 0, 0)) == beforePx);
        REQUIRE(static_cast<int>(h.sci(SCI_GETVSCROLLPIXELMAX, 0, 0)) == beforeMaxPx);
        REQUIRE(static_cast<int>(h.sci(SCI_DOCLINEFROMVISIBLE, static_cast<WPARAM>(beforeFv), 0)) == beforeDocLine);
        REQUIRE(static_cast<int>(h.sci(SCI_VISIBLEFROMDOCLINE, static_cast<WPARAM>(beforeDocLine), 0)) == beforeVisFromDoc);
        REQUIRE(std::abs(h.editorDocLineAtScrollPx(beforePx) - beforeFracLine) < 1e-6);
        h.sci(SCI_RELEASEDOCUMENT, 0, detachedDoc);

        auto* loader = reinterpret_cast<Scintilla::ILoader*>(h.sci(SCI_CREATELOADER, 0, SC_DOCUMENTOPTION_DEFAULT));
        REQUIRE(loader != nullptr);
        REQUIRE(static_cast<int>(h.sci(SCI_DOCLINEFROMVISIBLE, static_cast<WPARAM>(beforeFv), 0)) == beforeDocLine);
        REQUIRE(static_cast<int>(h.sci(SCI_VISIBLEFROMDOCLINE, static_cast<WPARAM>(beforeDocLine), 0)) == beforeVisFromDoc);
        REQUIRE(static_cast<int>(h.sci(SCI_GETVSCROLLPIXELMAX, 0, 0)) == beforeMaxPx);
        void* loadedDoc = loader->ConvertToDocument();
        if (loadedDoc) {
            h.sci(SCI_RELEASEDOCUMENT, 0, reinterpret_cast<LPARAM>(loadedDoc));
        }
    }

    // ------------------------------------------------------------------------
    // Regression 2: Creating a new file and switching back preserves exact
    // scroll position, caret, and selection across wrap modes, margins, and
    // offscreen carets without triggering spurious smooth-scroll wakes.
    // ------------------------------------------------------------------------
    auto verifyNewFileRoundTrip = [&](bool wrapEnabled, int targetPx, int anchorLine, int caretLine) {
        h.wordWrap = wrapEnabled;
        h.sci(SCI_SETDOCPOINTER, 0, doc0);
        h.sci(SCI_SETTABWIDTH, 4, 0);
        h.sci(SCI_SETWRAPMODE, wrapEnabled ? SC_WRAP_WORD : SC_WRAP_NONE, 0);
        h.updateEditorMargins();
        if (wrapEnabled) {
            h.sci(SCI_ENSUREVISIBLE, static_cast<WPARAM>(totalDocLines - 1), 0);
        }
        h.pump(50);

        const intptr_t anchorPos = static_cast<intptr_t>(h.sci(SCI_POSITIONFROMLINE, static_cast<WPARAM>(anchorLine), 0));
        const intptr_t caretPos = static_cast<intptr_t>(h.sci(SCI_POSITIONFROMLINE, static_cast<WPARAM>(caretLine), 0));
        h.sci(SCI_SETEMPTYSELECTION, static_cast<WPARAM>(caretPos), 0);
        if (anchorPos != caretPos) {
            h.sci(SCI_SETANCHOR, static_cast<WPARAM>(anchorPos), 0);
        }
        h.sci(SCI_SETVSCROLLPIXELPOS, static_cast<WPARAM>(targetPx), 0);
        h.pump(60);

        // Save active tab state, then create new empty document (both orders must match).
        const int beforePx = static_cast<int>(h.sci(SCI_GETVSCROLLPIXELPOS, 0, 0));
        const double savedTopDocLine = h.editorDocLineAtScrollPx(beforePx);
        const intptr_t savedCaret = static_cast<intptr_t>(h.sci(SCI_GETCURRENTPOS, 0, 0));
        const intptr_t savedAnchor = static_cast<intptr_t>(h.sci(SCI_GETANCHOR, 0, 0));

        const intptr_t newDoc = static_cast<intptr_t>(h.sci(SCI_CREATEDOCUMENT, 0, SC_DOCUMENTOPTION_DEFAULT));
        REQUIRE(newDoc != 0);
        // Even querying after SCI_CREATEDOCUMENT must match the pre-call value.
        REQUIRE(std::abs(h.editorDocLineAtScrollPx(beforePx) - savedTopDocLine) < 1e-6);

        // Switch to the new empty tab (changes line count to 1 -> shrinks line-number gutter from 4 to 3 digits).
        h.sci(SCI_SETDOCPOINTER, 0, newDoc);
        h.sci(SCI_SETTABWIDTH, 4, 0);
        h.sci(SCI_CLEARALL, 0, 0);
        h.updateEditorMargins();
        h.pump(50);
        REQUIRE(h.sci(SCI_GETLINECOUNT, 0, 0) == 1);

        // Switch back to original document using the fixed bindTabToEditor sequence.
        h.sci(SCI_WIN_CANCEL_SMOOTH_SCROLL, 0, 0);
        h.smoothWakeCount = 0;
        h.sci(SCI_SETDOCPOINTER, 0, doc0);
        h.sci(SCI_SETTABWIDTH, 4, 0);
        h.updateEditorMargins();
        h.restoreSelectionAndScroll(savedAnchor, savedCaret, savedTopDocLine, 0);
        InvalidateRect(h.editor, nullptr, FALSE);
        h.pump(100);

        const int afterPx = static_cast<int>(h.sci(SCI_GETVSCROLLPIXELPOS, 0, 0));
        const double afterTopDocLine = h.editorDocLineAtScrollPx(afterPx);
        REQUIRE(h.smoothWakeCount == 0);
        REQUIRE(std::abs(afterPx - beforePx) <= 1);
        REQUIRE(std::abs(afterTopDocLine - savedTopDocLine) < 0.05);
        REQUIRE(static_cast<intptr_t>(h.sci(SCI_GETCURRENTPOS, 0, 0)) == savedCaret);
        REQUIRE(static_cast<intptr_t>(h.sci(SCI_GETANCHOR, 0, 0)) == savedAnchor);

        h.sci(SCI_RELEASEDOCUMENT, 0, newDoc);
    };

    verifyNewFileRoundTrip(true, 0, 0, 0);
    verifyNewFileRoundTrip(true, 810, 0, 0);          // Caret at top, viewport scrolled down
    verifyNewFileRoundTrip(true, 3777, 0, 0);         // Deep scrolled, mid-line pixel offset
    verifyNewFileRoundTrip(true, 0, 600, 600);        // Caret far below viewport, scrolled to top
    verifyNewFileRoundTrip(true, 5400, 200, 220);     // Non-empty selection offscreen
    verifyNewFileRoundTrip(true, 5400, 220, 200);     // Reversed selection (anchor > caret)
    verifyNewFileRoundTrip(true, 999999, 0, 0);       // Clamped at very bottom of wrapped doc
    verifyNewFileRoundTrip(false, 1200, 0, 0);        // Word wrap OFF, scrolled down
    verifyNewFileRoundTrip(false, 0, 500, 500);       // Word wrap OFF, offscreen caret

    // ------------------------------------------------------------------------
    // Regression 3: Temporary SCI_SETDOCPOINTER swap (ensureTabDocumentLoaded /
    // inactive-tab Save As) restores exact wrapped scroll position.
    // ------------------------------------------------------------------------
    {
        h.wordWrap = true;
        h.sci(SCI_SETDOCPOINTER, 0, doc0);
        h.sci(SCI_SETTABWIDTH, 4, 0);
        h.sci(SCI_SETWRAPMODE, SC_WRAP_WORD, 0);
        h.updateEditorMargins();
        h.sci(SCI_ENSUREVISIBLE, static_cast<WPARAM>(totalDocLines - 1), 0);
        h.sci(SCI_SETVSCROLLPIXELPOS, 2750, 0);
        h.pump(50);

        const int beforePx = static_cast<int>(h.sci(SCI_GETVSCROLLPIXELPOS, 0, 0));
        const double beforeDocLine = h.editorDocLineAtScrollPx(beforePx);

        const intptr_t otherDoc = static_cast<intptr_t>(h.sci(SCI_CREATEDOCUMENT, 0, SC_DOCUMENTOPTION_DEFAULT));
        REQUIRE(otherDoc != 0);
        h.sci(SCI_SETDOCPOINTER, 0, otherDoc);
        const char* sample = "# Other tab\n";
        h.sci(SCI_ADDTEXT, 12, reinterpret_cast<LPARAM>(sample));
        h.sci(SCI_SETDOCPOINTER, 0, doc0);
        h.restoreSelectionAndScroll(0, 0, beforeDocLine, 0);
        h.pump(80);

        const int afterPx = static_cast<int>(h.sci(SCI_GETVSCROLLPIXELPOS, 0, 0));
        REQUIRE(std::abs(afterPx - beforePx) <= 1);
        h.sci(SCI_RELEASEDOCUMENT, 0, otherDoc);
    }

    return 0;
} catch (const std::exception& ex) {
    std::fprintf(stderr, "%s\n", ex.what());
    return 1;
} catch (...) {
    std::fprintf(stderr, "Unknown test failure in tests/editor_scroll.cpp\n");
    return 1;
}
