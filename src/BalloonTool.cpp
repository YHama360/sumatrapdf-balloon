/* Copyright 2026 the SumatraPDF project authors (see AUTHORS file).
   License: GPLv3 */

#include "base/Base.h"
#include "base/Win.h"
#include "gui/Dpi.h"
#include "gui/UIModels.h"
#include "gui/Layout.h"
#include "gui/win/WinGui.h"
#include "gui/PlatformFont.h"
#include "gui/Gfx.h"
#include "gui/VirtCtrl.h"
#include "Settings.h"
#include "AppSettings.h"
#include "DisplayMode.h"
#include "DocController.h"
#include "EngineBase.h"
#include "base/GuessFileType.h"
#include "EngineAll.h"
#include "DisplayModel.h"
#include "AIChatTypes.h"
#include "WindowTab.h"
#include "MainWindow.h"
#include "SumatraPDF.h"
#include "SumatraDialogs.h"
#include "Notifications.h"
#include "Theme.h"
#include "Translations.h"
#include "Commands.h"
#include "Toolbar.h"
#include "base/File.h"
#include <shellapi.h>
#include <mupdf/fitz.h>
#include "base/Pixmap.h"
#include "shared/PdfToolsCommon.h"
#include "BalloonTool.h"

#include <math.h>
#include <charconv>
#include <string>
#include <vector>
#include <bit>

// The balloon tool ("風船"): a small window with three modes.
//
//   閲覧 (view)    a plain PDF viewer; the tool does nothing
//   編集 (edit)    click to put a circle (a hit area) on a balloon of the
//                  drawing, drag it to move, drag its rim to resize,
//                  double-click to change its number, Ctrl+click to delete
//   ホバー (hover) the text for the number of the circle under the mouse is
//                  shown next to the cursor; a double-click adds that text,
//                  with a line break, to the box in the window, which can be
//                  copied or cleared
//
// A table (opened from the window) maps numbers to text. Everything is saved
// next to the document as "<file name>.balloons.txt" (UTF-8, tab separated)
// after every change. Nothing is ever sent anywhere.

enum class BalloonMode {
    View = 0,
    Edit = 1,
    Hover = 2,
};

enum class BalloonDrag {
    None,
    Move,
    Resize,
};

struct Balloon {
    int pageNo = 0;
    // center and radius in page coordinates
    float x = 0;
    float y = 0;
    float r = 0;
    std::string no;
};

struct BalloonText {
    std::string no;
    std::string text;
};

struct BalloonPanel : WindowBase {
    MainWindow* win = nullptr;
    u64 gen = 0;
    BalloonMode mode = BalloonMode::View;
    std::string loadedDoc; // utf-8, the document the data below is for
    std::string dataPath;  // utf-8
    std::vector<Balloon> balloons;
    std::vector<BalloonText> texts;
    int selected = -1;

    // edit mode: the press being dragged
    bool pressed = false;
    bool moved = false;
    BalloonDrag drag = BalloonDrag::None;
    int dragIdx = -1;
    Point downPt{};
    Balloon dragOrig;
    float lastRadius = 0;

    // hover mode: the circle the tooltip was last drawn for
    int lastHover = -1;
    // hover mode: a circle being dragged to the "準備" button
    bool hoverPress = false;
    bool hoverDragging = false;
    int hoverIdx = -1;
    Point hoverDown{};
    bool saveErrorShown = false;

    DropDown* modeList = nullptr;
    Checkbox* autoFit = nullptr;
    Checkbox* autoRead = nullptr;
    Checkbox* debugSave = nullptr;
    VirtButton* refitBtn = nullptr;
    VirtButton* debugBtn = nullptr;
    Edit* help = nullptr;
    VirtButton* tableBtn = nullptr;

    bool Create(MainWindow*, bool show);
    void EnsureDoc();
    void CancelPress();
    void OnModeChanged();
    void SetMode(BalloonMode);
    void UpdateHelp();
    void OpenTable(VirtMouseEvent* = nullptr);
    void RefitSelected(VirtMouseEvent* = nullptr);
    void OpenDebugFolder(VirtMouseEvent* = nullptr);
    void OnClose(WindowBase::CloseEvent*);
    void OnDestroy(WindowBase::DestroyEvent*);

    void Load();
    void Save();
    const std::string* FindText(const std::string& no) const;
    std::string NextNumber() const;
};

static u64 gBalloonGen = 0;

static void BlDeletePrep(MainWindow* win);

//--- strings and files

static Str BlS(const std::string& s) {
    return Str(s.c_str(), (int)s.size());
}

static std::string BlFromStr(Str s) {
    if (!s.s || s.len <= 0) {
        return {};
    }
    return std::string(s.s, (size_t)s.len);
}

static std::wstring BlToWide(const std::string& s, UINT cp = CP_UTF8) {
    if (s.empty()) {
        return {};
    }
    int n = MultiByteToWideChar(cp, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring res((size_t)n, L'\0');
    MultiByteToWideChar(cp, 0, s.data(), (int)s.size(), res.data(), n);
    return res;
}

static std::string BlToUtf8(const std::wstring& s) {
    if (s.empty()) {
        return {};
    }
    int n = WideCharToMultiByte(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0, nullptr, nullptr);
    std::string res((size_t)n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, s.data(), (int)s.size(), res.data(), n, nullptr, nullptr);
    return res;
}

static bool BlReadWholeFile(const std::string& path, std::string& out) {
    std::wstring wpath = BlToWide(path);
    HANDLE h = CreateFileW(wpath.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        return false;
    }
    LARGE_INTEGER size{};
    bool ok = GetFileSizeEx(h, &size) && size.QuadPart < (64LL << 20);
    if (ok) {
        out.assign((size_t)size.QuadPart, '\0');
        DWORD nRead = 0;
        ok = out.empty() || (::ReadFile(h, out.data(), (DWORD)out.size(), &nRead, nullptr) && nRead == out.size());
    }
    CloseHandle(h);
    return ok;
}

// writes to a temporary file first so a failed write never loses the old data
static bool BlWriteWholeFile(const std::string& path, const std::string& data) {
    std::wstring wpath = BlToWide(path);
    std::wstring tmp = wpath + L".tmp";
    HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        return false;
    }
    DWORD nWritten = 0;
    bool ok = data.empty() || (::WriteFile(h, data.data(), (DWORD)data.size(), &nWritten, nullptr) &&
                               nWritten == data.size());
    CloseHandle(h);
    if (!ok) {
        DeleteFileW(tmp.c_str());
        return false;
    }
    if (!MoveFileExW(tmp.c_str(), wpath.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        DeleteFileW(tmp.c_str());
        return false;
    }
    return true;
}

// the text of a file as utf-8: utf-8 (with or without BOM), else Shift_JIS
// (what Excel saves "CSV" as on Japanese Windows)
static std::string BlDecodeText(const std::string& raw) {
    std::string s = raw;
    if (s.size() >= 3 && (u8)s[0] == 0xEF && (u8)s[1] == 0xBB && (u8)s[2] == 0xBF) {
        s.erase(0, 3);
    }
    if (s.empty()) {
        return s;
    }
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), (int)s.size(), nullptr, 0);
    if (n > 0) {
        return s;
    }
    return BlToUtf8(BlToWide(s, 932));
}

static std::vector<std::string> BlSplitLines(const std::string& s) {
    std::vector<std::string> res;
    size_t start = 0;
    while (start <= s.size()) {
        size_t end = s.find('\n', start);
        if (end == std::string::npos) {
            end = s.size();
        }
        std::string line = s.substr(start, end - start);
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        res.push_back(line);
        start = end + 1;
    }
    return res;
}

static std::vector<std::string> BlSplitTabs(const std::string& s) {
    std::vector<std::string> res;
    size_t start = 0;
    while (true) {
        size_t end = s.find('\t', start);
        if (end == std::string::npos) {
            res.push_back(s.substr(start));
            break;
        }
        res.push_back(s.substr(start, end - start));
        start = end + 1;
    }
    return res;
}

static std::string BlTrim(const std::string& s) {
    size_t a = 0;
    size_t b = s.size();
    auto isWs = [](char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; };
    while (a < b && isWs(s[a])) {
        a++;
    }
    while (b > a && isWs(s[b - 1])) {
        b--;
    }
    // full-width space (U+3000) at either end
    std::string res = s.substr(a, b - a);
    const std::string fw = "\xE3\x80\x80";
    while (res.size() >= 3 && res.compare(0, 3, fw) == 0) {
        res.erase(0, 3);
    }
    while (res.size() >= 3 && res.compare(res.size() - 3, 3, fw) == 0) {
        res.erase(res.size() - 3);
    }
    return res;
}

// a text on one line: \ -> \\, line break -> \n, tab -> \t
static std::string BlEscape(const std::string& s) {
    std::string res;
    for (char c : s) {
        if (c == '\\') {
            res += "\\\\";
        } else if (c == '\n') {
            res += "\\n";
        } else if (c == '\t') {
            res += "\\t";
        } else if (c != '\r') {
            res += c;
        }
    }
    return res;
}

static std::string BlUnescape(const std::string& s) {
    std::string res;
    for (size_t i = 0; i < s.size(); i++) {
        char c = s[i];
        if (c == '\\' && i + 1 < s.size()) {
            char n = s[i + 1];
            if (n == 'n') {
                res += '\n';
                i++;
                continue;
            }
            if (n == 't') {
                res += '\t';
                i++;
                continue;
            }
            if (n == '\\') {
                res += '\\';
                i++;
                continue;
            }
        }
        res += c;
    }
    return res;
}

static std::string BlCrLf(const std::string& s) {
    std::string res;
    for (char c : s) {
        if (c == '\r') {
            continue;
        }
        if (c == '\n') {
            res += '\r';
        }
        res += c;
    }
    return res;
}

static std::string BlNoCr(const std::string& s) {
    std::string res;
    for (char c : s) {
        if (c != '\r') {
            res += c;
        }
    }
    return res;
}

static std::string BlFloatStr(float v) {
    char buf[64];
    auto r = std::to_chars(buf, buf + sizeof(buf), v);
    return std::string(buf, r.ptr);
}

static bool BlParseFloat(const std::string& s, float* v) {
    auto r = std::from_chars(s.data(), s.data() + s.size(), *v);
    return r.ec == std::errc() && isfinite(*v);
}

static bool BlParseInt(const std::string& s, int* v) {
    auto r = std::from_chars(s.data(), s.data() + s.size(), *v);
    return r.ec == std::errc();
}

static void BlSetEditText(Edit* e, const std::string& s) {
    std::string t = BlCrLf(s);
    e->SetText(BlS(t));
}

static std::string BlGetEditText(Edit* e) {
    return BlNoCr(BlFromStr(e->GetTextTemp()));
}

//--- saved data

void BalloonPanel::Load() {
    balloons.clear();
    texts.clear();
    std::string raw;
    if (dataPath.empty() || !BlReadWholeFile(dataPath, raw)) {
        return;
    }
    std::string data = BlDecodeText(raw);
    for (const std::string& line : BlSplitLines(data)) {
        std::vector<std::string> f = BlSplitTabs(line);
        if (f[0] == "B" && f.size() >= 6) {
            Balloon b;
            if (BlParseInt(f[1], &b.pageNo) && BlParseFloat(f[2], &b.x) && BlParseFloat(f[3], &b.y) &&
                BlParseFloat(f[4], &b.r) && b.r > 0) {
                b.no = BlUnescape(f[5]);
                balloons.push_back(b);
            }
        } else if (f[0] == "T" && f.size() >= 3) {
            BalloonText t{BlUnescape(f[1]), BlUnescape(f[2])};
            if (!t.no.empty() && !FindText(t.no)) {
                texts.push_back(t);
            }
        }
    }
}

void BalloonPanel::Save() {
    if (dataPath.empty()) {
        return;
    }
    std::string out = "SumatraBalloons\t1\n";
    for (const Balloon& b : balloons) {
        out += "B\t" + std::to_string(b.pageNo) + "\t" + BlFloatStr(b.x) + "\t" + BlFloatStr(b.y) + "\t" + BlFloatStr(b.r) +
               "\t" + BlEscape(b.no) + "\n";
    }
    for (const BalloonText& t : texts) {
        out += "T\t" + BlEscape(t.no) + "\t" + BlEscape(t.text) + "\n";
    }
    if (BlWriteWholeFile(dataPath, out)) {
        saveErrorShown = false;
        return;
    }
    if (!saveErrorShown && win) {
        saveErrorShown = true;
        std::string msg = "風船のデータを保存できませんでした: " + dataPath;
        ShowTemporaryNotification(win, BlS(msg), kNotif5SecsTimeOut);
    }
}

const std::string* BalloonPanel::FindText(const std::string& no) const {
    for (const BalloonText& t : texts) {
        if (t.no == no) {
            return &t.text;
        }
    }
    return nullptr;
}

// one more than the largest number used so far
std::string BalloonPanel::NextNumber() const {
    int maxNo = 0;
    for (const Balloon& b : balloons) {
        int n = 0;
        if (BlParseInt(b.no, &n) && std::to_string(n) == b.no && n > maxNo) {
            maxNo = n;
        }
    }
    return std::to_string(maxNo + 1);
}

void BalloonPanel::CancelPress() {
    if (hoverPress) {
        hoverPress = false;
        hoverDragging = false;
        hoverIdx = -1;
        ReleaseCapture();
        if (win) {
            win->RedrawCanvas();
        }
    }
    if (!pressed) {
        return;
    }
    if (dragIdx >= 0 && dragIdx < (int)balloons.size()) {
        balloons[dragIdx] = dragOrig;
    }
    pressed = false;
    ReleaseCapture();
}

// the data follows the document of the current tab
void BalloonPanel::EnsureDoc() {
    if (!win) {
        return;
    }
    WindowTab* tab = win->CurrentTab();
    std::string doc = tab ? BlFromStr(tab->filePath) : std::string();
    if (doc == loadedDoc) {
        return;
    }
    CancelPress();
    loadedDoc = doc;
    dataPath = doc.empty() ? std::string() : doc + ".balloons.txt";
    selected = -1;
    lastHover = -1;
    lastRadius = 0;
    saveErrorShown = false;
    Load();
}

//--- geometry

static Point BlCenterOnScreen(DisplayModel* dm, const Balloon& b) {
    return dm->CvtToScreen(b.pageNo, PointF(b.x, b.y));
}

static double BlRadiusOnScreen(DisplayModel* dm, const Balloon& b) {
    Point c = BlCenterOnScreen(dm, b);
    Point e = dm->CvtToScreen(b.pageNo, PointF(b.x + b.r, b.y));
    double dx = (double)e.x - c.x;
    double dy = (double)e.y - c.y;
    return sqrt((dx * dx) + (dy * dy));
}

// px screen pixels as a distance on the page
static float BlScreenToPage(DisplayModel* dm, int pageNo, Point pt, int px) {
    PointF a = dm->CvtFromScreen(pt, pageNo);
    PointF b = dm->CvtFromScreen(Point{pt.x + px, pt.y}, pageNo);
    double dx = (double)b.x - a.x;
    double dy = (double)b.y - a.y;
    return (float)sqrt((dx * dx) + (dy * dy));
}

// the circle at pt (screen), -1 if none. withRim: also a few pixels outside the
// circle, and *onRim tells if pt is on its edge (for resizing)
static int BlHitTest(BalloonPanel* p, DisplayModel* dm, Point pt, bool withRim, bool* onRim) {
    int best = -1;
    double bestRel = 0;
    bool bestOnRim = false;
    double tol = DpiScale(5);
    for (int i = 0; i < (int)p->balloons.size(); i++) {
        const Balloon& b = p->balloons[i];
        if (!dm->ValidPageNo(b.pageNo) || !dm->PageVisible(b.pageNo)) {
            continue;
        }
        Point c = BlCenterOnScreen(dm, b);
        double rs = BlRadiusOnScreen(dm, b);
        double dx = (double)pt.x - c.x;
        double dy = (double)pt.y - c.y;
        double d = sqrt((dx * dx) + (dy * dy));
        double reach = withRim ? rs + tol : rs;
        if (d > reach) {
            continue;
        }
        double rel = rs > 0 ? d / rs : 0;
        if (best < 0 || rel < bestRel) {
            best = i;
            bestRel = rel;
            bestOnRim = withRim && rs > 3 * tol && fabs(d - rs) <= tol;
        }
    }
    if (onRim) {
        *onRim = bestOnRim;
    }
    return best;
}

//--- the window

void BalloonPanel::UpdateHelp() {
    Str s;
    switch (mode) {
        case BalloonMode::View:
            s = StrL("閲覧モード：普通のPDFビューアーとして動きます。");
            break;
        case BalloonMode::Edit:
            s = StrL("編集モード：風船の中をクリックで円を置く（自動で合わせて番号を読む）／中をドラッグで移動／"
                     "縁をドラッグで大きさ変更／ダブルクリックで番号を変更／Ctrl+クリックで削除");
            break;
        case BalloonMode::Hover:
            s = StrL("ホバー表示モード：円にマウスを乗せると文字を表示／円をツールバーの「準備」へドラッグすると準備リストに追加");
            break;
    }
    help->SetText(s);
}

void BalloonPanel::SetMode(BalloonMode m) {
    CancelPress();
    mode = m;
    lastHover = -1;
    if (m != BalloonMode::Edit) {
        selected = -1;
    }
    if (CbGetCurrentSelection(modeList) != (int)m) {
        CbSetCurrentSelection(modeList, (int)m);
    }
    UpdateHelp();
    if (win) {
        win->RedrawCanvas();
        ToolbarUpdateStateForWindow(win, false);
    }
}

void BalloonPanel::OnModeChanged() {
    int sel = CbGetCurrentSelection(modeList);
    if (sel < 0 || sel > 2) {
        sel = 0;
    }
    SetMode((BalloonMode)sel);
    if (win) {
        HwndSetFocus(win->hwndFrame);
    }
}

// the close button only hides the window; the mode keeps working
void BalloonPanel::OnClose(WindowBase::CloseEvent*) {
    SetIsVisible(false);
    if (win) {
        HwndSetFocus(win->hwndFrame);
    }
}

void BalloonPanel::OnDestroy(WindowBase::DestroyEvent*) {
    CloseBalloonPanel(win);
}

static Edit* BlNewPanelEdit(HWND parent, PlatformFont* font, int lines, bool readOnly, bool border) {
    Edit::CreateArgs args;
    args.parent = parent;
    args.font = font;
    args.withBorder = border;
    args.isMultiLine = lines > 1;
    args.idealSizeLines = lines;
    args.isRtl = IsUIRtl();
    auto* e = new Edit();
    e->SetColors(ThemeWindowTextColor(), ThemeWindowControlBackgroundColor());
    e->Create(args);
    if (readOnly) {
        SendMessageW(e->hwnd, EM_SETREADONLY, TRUE, 0);
    }
    return e;
}

bool BalloonPanel::Create(MainWindow* mainWin, bool show) {
    win = mainWin;
    gen = ++gBalloonGen;
    SetFont(GetAppFont());
    CreateCustomArgs args;
    args.owner = win->hwndFrame;
    args.title = StrL("風船（図面ラベル）");
    args.visible = false;
    args.style = WS_POPUPWINDOW | WS_CAPTION;
    args.font = GetFont();
    CreateCustom(args);
    if (!hwnd) {
        return false;
    }
    onClose = MkMethod1<BalloonPanel, WindowBase::CloseEvent*, &BalloonPanel::OnClose>(this);
    onDestroy = MkMethod1<BalloonPanel, WindowBase::DestroyEvent*, &BalloonPanel::OnDestroy>(this);

    auto* box = new VBox();
    box->alignCross = CrossAxisAlign::Stretch;
    box->gap = DpiScale(6);

    auto* top = new HBox();
    top->gap = DpiScale(8);
    top->alignCross = CrossAxisAlign::CrossCenter;
    top->AddChild(NewVirtText({.s = StrL("モード:"), .font = font, .isRtl = IsUIRtl()}));
    DropDown::CreateArgs ddArgs;
    ddArgs.parent = hwnd;
    ddArgs.font = font;
    ddArgs.isRtl = IsUIRtl();
    modeList = new DropDown();
    modeList->Create(ddArgs);
    // in BalloonMode order
    StrVec items;
    items.Append(StrL("閲覧（通常）"));
    items.Append(StrL("編集"));
    items.Append(StrL("ホバー表示"));
    modeList->SetItems(items);
    CbSetCurrentSelection(modeList, 0);
    modeList->onSelectionChanged = MkMethod0<BalloonPanel, &BalloonPanel::OnModeChanged>(this);
    top->AddChild(modeList, 1);
    tableBtn = NewThemedButton(hwnd, StrL("対応表を編集..."), font, false);
    tableBtn->onClick = MkMethod1<BalloonPanel, VirtMouseEvent*, &BalloonPanel::OpenTable>(this);
    top->AddChild(tableBtn);
    box->AddChild(top);

    auto* opts = new HBox();
    opts->gap = DpiScale(12);
    opts->alignCross = CrossAxisAlign::CrossCenter;
    autoFit = NewDlgCheckbox(hwnd, StrL("円を風船に自動で合わせる"), font, true);
    autoRead = NewDlgCheckbox(hwnd, StrL("番号を自動で読み取る"), font, true);
    opts->AddChild(autoFit);
    opts->AddChild(autoRead);
    box->AddChild(opts);
    auto* refitRow = new HBox();
    refitRow->alignCross = CrossAxisAlign::CrossCenter;
    refitBtn = NewThemedButton(hwnd, StrL("選択中の円を合わせ直す"), font, false);
    refitBtn->onClick = MkMethod1<BalloonPanel, VirtMouseEvent*, &BalloonPanel::RefitSelected>(this);
    refitRow->AddChild(refitBtn);
    box->AddChild(refitRow);
    auto* debugRow = new HBox();
    debugRow->gap = DpiScale(12);
    debugRow->alignCross = CrossAxisAlign::CrossCenter;
    debugSave = NewDlgCheckbox(hwnd, StrL("診断用の画像を保存する"), font, true);
    debugBtn = NewThemedButton(hwnd, StrL("診断フォルダを開く"), font, false);
    debugBtn->onClick = MkMethod1<BalloonPanel, VirtMouseEvent*, &BalloonPanel::OpenDebugFolder>(this);
    debugRow->AddChild(debugSave);
    debugRow->AddChild(debugBtn);
    box->AddChild(debugRow);

    help = BlNewPanelEdit(hwnd, font, 2, true, false);
    box->AddChild(help);

    layout = new Padding(box, DpiScaledInsets(8));

    EnsureDoc();
    UpdateHelp();

    SizeToLayout(this, layout, DpiScale(460), 0, win->hwndFrame);
    // the top left of the canvas, where it covers the least of a drawing
    RECT rc{};
    GetWindowRect(win->hwndCanvas, &rc);
    SetWindowPos(hwnd, nullptr, rc.left + DpiScale(16), rc.top + DpiScale(16), 0, 0,
                 SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
    UpdateTheme();
    SetIsVisible(show);
    return true;
}

static BalloonPanel* GetOrCreatePanel(MainWindow* win, bool show) {
    if (win->balloonPanel) {
        return win->balloonPanel;
    }
    WindowTab* tab = win->CurrentTab();
    if (!win->AsFixed() || !tab || len(tab->filePath) == 0) {
        return nullptr;
    }
    auto* panel = new BalloonPanel();
    win->balloonPanel = panel;
    if (!panel->Create(win, show)) {
        win->balloonPanel = nullptr;
        delete panel;
        return nullptr;
    }
    return panel;
}

void ToggleBalloonPanel(MainWindow* win) {
    if (auto* p = win->balloonPanel) {
        bool visible = IsWindowVisible(p->hwnd) != 0;
        p->SetIsVisible(!visible);
        if (visible) {
            HwndSetFocus(win->hwndFrame);
        }
        return;
    }
    GetOrCreatePanel(win, true);
}

void ToggleBalloonHover(MainWindow* win) {
    BalloonPanel* p = GetOrCreatePanel(win, false);
    if (!p) {
        return;
    }
    p->EnsureDoc();
    bool on = p->mode != BalloonMode::Hover;
    p->SetMode(on ? BalloonMode::Hover : BalloonMode::View);
    Str msg = on ? StrL("風船ホバー表示：オン") : StrL("風船ホバー表示：オフ");
    if (on && p->balloons.empty()) {
        msg = StrL("風船ホバー表示：オン（この図面には円がまだありません。風船の窓の「編集」で置けます）");
    }
    ShowTemporaryNotification(win, msg, 2500);
}

void ToggleBalloonEdit(MainWindow* win) {
    BalloonPanel* p = GetOrCreatePanel(win, false);
    if (!p) {
        return;
    }
    p->EnsureDoc();
    bool on = p->mode != BalloonMode::Edit;
    p->SetMode(on ? BalloonMode::Edit : BalloonMode::View);
    ShowTemporaryNotification(win, on ? StrL("風船編集：オン（風船の中をクリックで円を置く）") : StrL("風船編集：オフ"),
                              2500);
}

bool BalloonEditIsOn(MainWindow* win) {
    return win && win->balloonPanel && win->balloonPanel->mode == BalloonMode::Edit;
}

bool BalloonPanelIsVisible(MainWindow* win) {
    return win && win->balloonPanel && IsWindowVisible(win->balloonPanel->hwnd);
}

bool BalloonHoverIsOn(MainWindow* win) {
    return win && win->balloonPanel && win->balloonPanel->mode == BalloonMode::Hover;
}

void BalloonOnDocChanging(MainWindow* win) {
    auto* p = win ? win->balloonPanel : nullptr;
    if (!p) {
        return;
    }
    p->CancelPress();
    p->lastHover = -1;
}

void CloseBalloonPanel(MainWindow* win) {
    BlDeletePrep(win);
    if (!win || !win->balloonPanel) {
        return;
    }
    auto* panel = win->balloonPanel;
    win->balloonPanel = nullptr;
    panel->CancelPress();
    panel->win = nullptr;
    panel->SetIsVisible(false);
    panel->ScheduleDelete();
    win->RedrawCanvas();
}

bool BalloonOnEsc(MainWindow* win) {
    auto* p = win ? win->balloonPanel : nullptr;
    if (!p) {
        return false;
    }
    if (p->pressed || p->hoverPress) {
        p->CancelPress();
        win->RedrawCanvas();
        return true;
    }
    if (p->mode != BalloonMode::View) {
        bool wasHover = p->mode == BalloonMode::Hover;
        p->SetMode(BalloonMode::View);
        if (wasHover && !IsWindowVisible(p->hwnd)) {
            ShowTemporaryNotification(win, StrL("風船ホバー表示：オフ"), 2000);
        }
        return true;
    }
    return false;
}

//--- the table of numbers and texts

struct BalloonTableWnd : WindowBase {
    BalloonPanel* panel = nullptr;
    MainWindow* win = nullptr;
    u64 gen = 0;
    Edit* edit = nullptr;

    bool Create(BalloonPanel*);
    void Ok(VirtMouseEvent* = nullptr);
    void Cancel(VirtMouseEvent* = nullptr);
    void ImportCsv(VirtMouseEvent* = nullptr);
    void OnClose(WindowBase::CloseEvent*);
};

// "12<tab>text", "12: text", "12：text" or "12, text"; false for an empty line
static bool BlParseTableLine(const std::string& line, BalloonText* out) {
    std::string s = BlTrim(line);
    if (s.empty()) {
        return false;
    }
    size_t pos = s.find('\t');
    size_t sepLen = 1;
    if (pos == std::string::npos) {
        size_t colon = s.find(':');
        size_t fwColon = s.find("\xEF\xBC\x9A"); // ：
        size_t comma = s.find(',');
        pos = colon;
        if (fwColon != std::string::npos && (pos == std::string::npos || fwColon < pos)) {
            pos = fwColon;
            sepLen = 3;
        }
        if (pos == std::string::npos) {
            pos = comma;
            sepLen = 1;
        }
    }
    if (pos == std::string::npos) {
        out->no = s;
        out->text.clear();
    } else {
        out->no = BlTrim(s.substr(0, pos));
        out->text = BlUnescape(BlTrim(s.substr(pos + sepLen)));
    }
    return !out->no.empty();
}

static std::vector<BalloonText> BlParseTable(const std::string& content) {
    std::vector<BalloonText> res;
    for (const std::string& line : BlSplitLines(content)) {
        BalloonText t;
        if (!BlParseTableLine(line, &t)) {
            continue;
        }
        bool replaced = false;
        for (BalloonText& e : res) {
            if (e.no == t.no) {
                e.text = t.text;
                replaced = true;
            }
        }
        if (!replaced) {
            res.push_back(t);
        }
    }
    return res;
}

// rows of a CSV (or tab separated) file; fields may be "quoted, with ""quotes"""
static std::vector<std::vector<std::string>> BlParseCsv(const std::string& s) {
    std::vector<std::vector<std::string>> rows;
    size_t firstEnd = s.find('\n');
    std::string first = s.substr(0, firstEnd == std::string::npos ? s.size() : firstEnd);
    char sep = (first.find('\t') != std::string::npos && first.find(',') == std::string::npos) ? '\t' : ',';
    std::vector<std::string> row;
    std::string field;
    bool inQuotes = false;
    bool any = false;
    for (size_t i = 0; i < s.size(); i++) {
        char c = s[i];
        if (inQuotes) {
            if (c == '"') {
                if (i + 1 < s.size() && s[i + 1] == '"') {
                    field += '"';
                    i++;
                } else {
                    inQuotes = false;
                }
            } else if (c != '\r') {
                field += c;
            }
            continue;
        }
        if (c == '"') {
            inQuotes = true;
            any = true;
        } else if (c == sep) {
            row.push_back(field);
            field.clear();
            any = true;
        } else if (c == '\n') {
            row.push_back(field);
            rows.push_back(row);
            row.clear();
            field.clear();
            any = false;
        } else if (c != '\r') {
            field += c;
            any = true;
        }
    }
    if (any || !field.empty()) {
        row.push_back(field);
        rows.push_back(row);
    }
    return rows;
}

void BalloonTableWnd::ImportCsv(VirtMouseEvent*) {
    WCHAR path[MAX_PATH * 2]{};
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = hwnd;
    ofn.lpstrFile = path;
    ofn.nMaxFile = dimof(path);
    ofn.lpstrFilter = L"CSV / テキスト (*.csv;*.tsv;*.txt)\0*.csv;*.tsv;*.txt\0すべてのファイル (*.*)\0*.*\0\0";
    ofn.Flags = OFN_EXPLORER | OFN_NOCHANGEDIR | OFN_PATHMUSTEXIST | OFN_FILEMUSTEXIST;
    if (!GetOpenFileNameW(&ofn)) {
        return;
    }
    std::string raw;
    if (!BlReadWholeFile(BlToUtf8(std::wstring(path)), raw)) {
        MessageBoxW(hwnd, L"ファイルを読めませんでした。", L"風船", MB_OK | MB_ICONWARNING);
        return;
    }
    std::string added;
    int n = 0;
    for (const auto& row : BlParseCsv(BlDecodeText(raw))) {
        if (row.empty()) {
            continue;
        }
        std::string no = BlTrim(row[0]);
        std::string text = row.size() > 1 ? BlTrim(row[1]) : std::string();
        if (no.empty() || no == "番号" || no == "No" || no == "No." || no == "NO" || no == "no") {
            continue;
        }
        added += no + "\t" + BlEscape(text) + "\n";
        n++;
    }
    if (n == 0) {
        MessageBoxW(hwnd, L"読み込める行がありませんでした。\n1列目に番号、2列目に文字を入れてください。", L"風船",
                    MB_OK | MB_ICONWARNING);
        return;
    }
    std::string cur = BlGetEditText(edit);
    if (!cur.empty() && cur.back() != '\n') {
        cur += "\n";
    }
    BlSetEditText(edit, cur + added);
}

void BalloonTableWnd::Ok(VirtMouseEvent*) {
    std::vector<BalloonText> texts = BlParseTable(BlGetEditText(edit));
    ScheduleDelete();
    // the panel may have been closed (and deleted) while the table was open
    BalloonPanel* p = win ? win->balloonPanel : nullptr;
    if (!p || p->gen != gen) {
        return;
    }
    p->texts = texts;
    p->Save();
    if (p->win) {
        p->win->RedrawCanvas();
    }
}

void BalloonTableWnd::Cancel(VirtMouseEvent*) {
    ScheduleDelete();
}

void BalloonTableWnd::OnClose(WindowBase::CloseEvent*) {
    ScheduleDelete();
}

bool BalloonTableWnd::Create(BalloonPanel* p) {
    panel = p;
    win = p->win;
    gen = p->gen;
    PlatformFont* font = DlgUiFont(kToolDlgTextFontPx);
    SetFont(font);
    Color textColor = ThemeWindowTextColor();
    if (!CreateToolDialog(this, p->hwnd, StrL("対応表（番号と文字）"), font, textColor,
                          ThemeWindowControlBackgroundColor())) {
        return false;
    }
    closeOnEsc = true;
    onClose = MkMethod1<BalloonTableWnd, WindowBase::CloseEvent*, &BalloonTableWnd::OnClose>(this);

    auto* col = new VBox();
    col->alignCross = CrossAxisAlign::Stretch;
    Str intro = StrL("1行に1つずつ「番号 タブ 文字」または「番号: 文字」と書きます。"
                     "Excelの2列（番号と文字）をコピーしてそのまま貼り付けられます。"
                     "文字の途中で改行したいときは \\n と書きます。");
    col->AddChild(NewDlgCaption(intro, font, ThemeWindowDarkerTextColor()));

    Edit::CreateArgs args;
    args.parent = hwnd;
    args.font = font;
    args.withBorder = true;
    args.isMultiLine = true;
    args.noWrap = true;
    args.idealSizeLines = 16;
    edit = new Edit();
    edit->SetColors(textColor, ThemeWindowControlBackgroundColor());
    edit->Create(args);
    col->AddChild(new Padding(edit, DpiScaledInsets(4, kToolDlgPadDx, 4, kToolDlgPadDx)));

    // the current table, then the numbers on the drawing that have no text yet
    std::string content;
    for (const BalloonText& t : p->texts) {
        content += t.no + "\t" + BlEscape(t.text) + "\n";
    }
    std::vector<std::string> missing;
    for (const Balloon& b : p->balloons) {
        if (b.no.empty() || p->FindText(b.no)) {
            continue;
        }
        bool seen = false;
        for (const std::string& m : missing) {
            seen = seen || m == b.no;
        }
        if (!seen) {
            missing.push_back(b.no);
        }
    }
    for (const std::string& m : missing) {
        content += m + "\t\n";
    }
    BlSetEditText(edit, content);

    auto* importBtn = NewDlgButton(hwnd, StrL("CSVを読み込む..."), font, DlgButtonStyle::Outline, false);
    importBtn->onClick = MkMethod1<BalloonTableWnd, VirtMouseEvent*, &BalloonTableWnd::ImportCsv>(this);
    auto* cancel = NewDlgButton(hwnd, StrL("キャンセル"), font, DlgButtonStyle::Outline, false);
    cancel->onClick = MkMethod1<BalloonTableWnd, VirtMouseEvent*, &BalloonTableWnd::Cancel>(this);
    auto* ok = NewDlgButton(hwnd, StrL("OK"), font, DlgButtonStyle::Filled, false);
    ok->onClick = MkMethod1<BalloonTableWnd, VirtMouseEvent*, &BalloonTableWnd::Ok>(this);
    col->AddChild(NewDlgFooter(cancel, ok, importBtn));
    layout = col;
    SizeToLayout(this, layout, DpiScale(560), 0, p->win ? p->win->hwndFrame : nullptr);
    UpdateTheme();
    SetIsVisible(true);
    HwndSetFocus(edit->hwnd);
    return true;
}

void BalloonPanel::OpenTable(VirtMouseEvent*) {
    EnsureDoc();
    auto* wnd = new BalloonTableWnd();
    if (!wnd->Create(this)) {
        delete wnd;
        return;
    }
    RunModalWindow(wnd->hwnd, hwnd);
}

//--- the number of a circle

struct BalloonNumberInput {
    MainWindow* win = nullptr;
    u64 gen = 0;
    int idx = -1;
};

static void ApplyBalloonNumber(BalloonNumberInput* data, Str text) {
    MainWindow* win = data->win;
    u64 gen = data->gen;
    int idx = data->idx;
    delete data;
    BalloonPanel* p = win ? win->balloonPanel : nullptr;
    if (!p || p->gen != gen || idx < 0 || idx >= (int)p->balloons.size()) {
        return;
    }
    std::string no = BlTrim(BlFromStr(text));
    if (no.empty()) {
        return;
    }
    p->balloons[idx].no = no;
    p->Save();
    win->RedrawCanvas();
}

static void BlPromptNumber(BalloonPanel* p, int idx) {
    if (!p->win || idx < 0 || idx >= (int)p->balloons.size()) {
        return;
    }
    auto* data = new BalloonNumberInput{p->win, p->gen, idx};
    std::string cur = p->balloons[idx].no;
    ShowDocumentTextDialog(p->win, StrL("風船の番号"), StrL("番号:"), BlS(cur), MkFunc1(ApplyBalloonNumber, data));
}

//--- finding the circle of a balloon in the page image, reading its number

struct BlGray {
    int w = 0;
    int h = 0;
    std::vector<u8> px;
    u8 At(int x, int y) const { return px[(size_t)y * w + x]; }
};

// renders rect (page coordinates, unrotated) at zoom as 8-bit gray on white
static bool BlRenderGray(DisplayModel* dm, int pageNo, RectF rect, float zoom, BlGray& img) {
    RenderPageArgs args(pageNo, zoom, 0, &rect, RenderTarget::Export);
    Pixmap* bmp = PixmapToBgra(dm->GetEngine()->RenderPage(args));
    if (!bmp || !bmp->data || bmp->width <= 0 || bmp->height <= 0) {
        FreePixmap(bmp);
        return false;
    }
    img.w = bmp->width;
    img.h = bmp->height;
    img.px.assign((size_t)img.w * img.h, 255);
    for (int y = 0; y < img.h; y++) {
        const u8* row = bmp->data + (size_t)y * bmp->stride;
        for (int x = 0; x < img.w; x++) {
            const u8* p = row + (size_t)x * 4;
            int g = (p[0] * 29 + p[1] * 150 + p[2] * 77) >> 8;
            if (bmp->hasAlpha) {
                int a = p[3];
                g = bmp->premultiplied ? g + (255 - a) : ((g * a) + (255 * (255 - a))) / 255;
                g = g > 255 ? 255 : g;
            }
            img.px[(size_t)y * img.w + x] = (u8)g;
        }
    }
    FreePixmap(bmp);
    return true;
}

// The ink threshold: pixels darker than it are ink. Taken from the spread
// between the paper (bright end) and the darkest ink, so that thin, light gray
// lines count as ink too. -1 if the crop has no ink at all.
static int BlInkThreshold(const BlGray& img) {
    int hist[256] = {};
    for (u8 v : img.px) {
        hist[v]++;
    }
    int n = (int)img.px.size();
    if (n == 0) {
        return -1;
    }
    auto percentile = [&](double p) {
        int want = (int)(n * p);
        int acc = 0;
        for (int i = 0; i < 256; i++) {
            acc += hist[i];
            if (acc > want) {
                return i;
            }
        }
        return 255;
    };
    int ink = percentile(0.002);
    int paper = percentile(0.60);
    if (paper - ink < 20) {
        return -1;
    }
    return ink + ((paper - ink) * 6) / 10;
}

constexpr int kBlAngleBins = 64;

struct BlCircle {
    double cx = 0;
    double cy = 0;
    double r = 0;
    int coverage = 0; // angle bins (of kBlAngleBins) with ink at r
};

// The circle around (clickX, clickY): the ring of ink, centered near the click,
// that goes around it most completely. rMin / rMax in pixels.
static bool BlFindCircle(const BlGray& img, int clickX, int clickY, int rMin, int rMax, BlCircle& out,
                         std::string& why) {
    int t = BlInkThreshold(img);
    if (t < 0) {
        why = "no ink";
        return false;
    }
    // ink pixels, thinned to the ones next to paper (the edges of the strokes);
    // thin lines are all edge
    std::vector<int> ex;
    std::vector<int> ey;
    for (int y = 1; y < img.h - 1; y++) {
        for (int x = 1; x < img.w - 1; x++) {
            if (img.At(x, y) > t) {
                continue;
            }
            if (img.At(x - 1, y) > t || img.At(x + 1, y) > t || img.At(x, y - 1) > t || img.At(x, y + 1) > t) {
                ex.push_back(x);
                ey.push_back(y);
            }
        }
    }
    if (ex.size() < 16) {
        why = "too little ink (" + std::to_string(ex.size()) + " px)";
        return false;
    }
    // distance and angle bin for every offset up to rMax + 1
    int R = rMax + 1;
    int side = (2 * R) + 1;
    std::vector<short> distTab((size_t)side * side);
    std::vector<u8> angTab((size_t)side * side);
    for (int dy = -R; dy <= R; dy++) {
        for (int dx = -R; dx <= R; dx++) {
            double d = sqrt((double)(dx * dx) + (dy * dy));
            double a = atan2((double)dy, (double)dx);
            int bin = (int)floor((a + M_PI) / (2 * M_PI) * kBlAngleBins);
            bin = bin < 0 ? 0 : (bin >= kBlAngleBins ? kBlAngleBins - 1 : bin);
            size_t i = (size_t)(dy + R) * side + (dx + R);
            distTab[i] = (short)lround(d);
            angTab[i] = (u8)bin;
        }
    }
    std::vector<u64> bits((size_t)R + 2);
    auto score = [&](int cx, int cy, BlCircle& best) {
        std::fill(bits.begin(), bits.end(), 0);
        for (size_t k = 0; k < ex.size(); k++) {
            int dx = ex[k] - cx;
            int dy = ey[k] - cy;
            if (dx < -R || dx > R || dy < -R || dy > R) {
                continue;
            }
            size_t i = (size_t)(dy + R) * side + (dx + R);
            int d = distTab[i];
            if (d > R) {
                continue;
            }
            bits[d] |= (u64)1 << angTab[i];
        }
        double cdx = (double)clickX - cx;
        double cdy = (double)clickY - cy;
        double clickD = sqrt((cdx * cdx) + (cdy * cdy));
        for (int r = rMin; r <= rMax; r++) {
            // the click has to be inside the circle
            if (clickD > r * 0.95) {
                continue;
            }
            u64 m = bits[r - 1] | bits[r] | bits[r + 1];
            int cov = std::popcount(m);
            // a fuller ring wins; one nearly as full but larger wins too (the
            // digits inside a balloon make small partial rings)
            bool better = cov > best.coverage + 2 || (cov >= best.coverage - 2 && r > best.r);
            if (best.coverage == 0 || better) {
                best.cx = cx;
                best.cy = cy;
                best.r = r;
                best.coverage = cov;
            }
        }
    };
    // coarse search for the center, then a fine one around the best
    BlCircle best;
    int step = rMax > 30 ? 3 : 2;
    for (int cy = clickY - rMax; cy <= clickY + rMax; cy += step) {
        for (int cx = clickX - rMax; cx <= clickX + rMax; cx += step) {
            if ((cx - clickX) * (cx - clickX) + (cy - clickY) * (cy - clickY) > rMax * rMax) {
                continue;
            }
            score(cx, cy, best);
        }
    }
    if (best.coverage == 0) {
        why = "no ring";
        return false;
    }
    BlCircle fine = best;
    int bx = (int)best.cx;
    int by = (int)best.cy;
    for (int cy = by - step; cy <= by + step; cy++) {
        for (int cx = bx - step; cx <= bx + step; cx++) {
            score(cx, cy, fine);
        }
    }
    out = fine;
    why = "threshold " + std::to_string(t) + ", edges " + std::to_string(ex.size()) + ", coverage " +
          std::to_string(out.coverage) + "/64";
    // at least ~60% of the way around
    return out.coverage >= (kBlAngleBins * 6) / 10;
}

//--- diagnostics: images and a log in %TEMP%\SumatraBalloon

static bool gBlDebug = false;
static int gBlDebugSeq = 0;

static std::string BlDebugDir() {
    WCHAR tmp[MAX_PATH + 1]{};
    DWORD n = GetTempPathW(MAX_PATH, tmp);
    if (n == 0 || n > MAX_PATH) {
        return {};
    }
    std::wstring dir = std::wstring(tmp) + L"SumatraBalloon";
    CreateDirectoryW(dir.c_str(), nullptr);
    return BlToUtf8(dir);
}

struct BlMark {
    double x = 0;
    double y = 0;
    double r = 0; // 0: a cross
    u8 cr = 0;
    u8 cg = 0;
    u8 cb = 0;
};

// a 24-bit .bmp of img with circles / crosses drawn over it
static void BlSaveBmp(const std::string& name, const BlGray& img, const std::vector<BlMark>& marks) {
    std::string dir = BlDebugDir();
    if (dir.empty() || img.w <= 0 || img.h <= 0) {
        return;
    }
    int rowBytes = ((img.w * 3) + 3) & ~3;
    std::vector<u8> rgb((size_t)rowBytes * img.h, 255);
    auto put = [&](int x, int y, u8 r, u8 g, u8 b) {
        if (x < 0 || y < 0 || x >= img.w || y >= img.h) {
            return;
        }
        // bmp rows go bottom up
        u8* p = rgb.data() + (size_t)(img.h - 1 - y) * rowBytes + (size_t)x * 3;
        p[0] = b;
        p[1] = g;
        p[2] = r;
    };
    for (int y = 0; y < img.h; y++) {
        for (int x = 0; x < img.w; x++) {
            u8 v = img.At(x, y);
            put(x, y, v, v, v);
        }
    }
    for (const BlMark& m : marks) {
        if (m.r <= 0) {
            for (int d = -6; d <= 6; d++) {
                put((int)lround(m.x) + d, (int)lround(m.y), m.cr, m.cg, m.cb);
                put((int)lround(m.x), (int)lround(m.y) + d, m.cr, m.cg, m.cb);
            }
            continue;
        }
        int steps = (int)(m.r * 8) + 16;
        for (int i = 0; i < steps; i++) {
            double a = 2 * M_PI * i / steps;
            put((int)lround(m.x + m.r * cos(a)), (int)lround(m.y + m.r * sin(a)), m.cr, m.cg, m.cb);
        }
    }
    BITMAPFILEHEADER fh{};
    BITMAPINFOHEADER ih{};
    ih.biSize = sizeof(ih);
    ih.biWidth = img.w;
    ih.biHeight = img.h;
    ih.biPlanes = 1;
    ih.biBitCount = 24;
    ih.biCompression = BI_RGB;
    ih.biSizeImage = (DWORD)rgb.size();
    fh.bfType = 0x4D42; // "BM"
    fh.bfOffBits = sizeof(fh) + sizeof(ih);
    fh.bfSize = fh.bfOffBits + ih.biSizeImage;
    std::string data((const char*)&fh, sizeof(fh));
    data.append((const char*)&ih, sizeof(ih));
    data.append((const char*)rgb.data(), rgb.size());
    BlWriteWholeFile(dir + "\\" + name, data);
}

static void BlDebugLog(const std::string& line) {
    if (!gBlDebug) {
        return;
    }
    std::string dir = BlDebugDir();
    if (dir.empty()) {
        return;
    }
    std::string path = dir + "\\log.txt";
    std::string cur;
    BlReadWholeFile(path, cur);
    SYSTEMTIME st{};
    GetLocalTime(&st);
    char ts[32];
    snprintf(ts, sizeof(ts), "%02d:%02d:%02d ", st.wHour, st.wMinute, st.wSecond);
    cur += ts + line + "\r\n";
    BlWriteWholeFile(path, cur);
}

static std::string BlSeqName(const char* what) {
    char buf[64];
    snprintf(buf, sizeof(buf), "%03d_%s.bmp", gBlDebugSeq, what);
    return buf;
}

//--- reading the number: Tesseract (built into SumatraPDF through MuPDF)

// MuPDF's wrapper around Tesseract (ext/mupdf/source/fitz/tessocr.cpp)
extern "C" {
void* ocr_init(fz_context* ctx, const char* lang, const char* datadir, fz_options* options);
void ocr_fin(fz_context* ctx, void* api);
void ocr_recognise(fz_context* ctx, void* api, fz_pixmap* pix,
                   void (*callback)(fz_context* ctx, void* arg, int unicode, const char* font_name,
                                    const int* line_bbox, const int* word_bbox, const int* char_bbox, int pointsize),
                   int (*progress)(fz_context* ctx, void* arg, int progress), void* arg);
}

// the folder with eng.traineddata: "tessdata" next to the exe, else where
// SumatraPDF's own OCR looks (TESSDATA_PREFIX, its app data folder)
static std::string BlTessDataDir() {
    Str exeDir = GetSelfExeDirTemp();
    std::string dir = BlFromStr(exeDir) + "\\tessdata";
    std::wstring wfile = BlToWide(dir + "\\eng.traineddata");
    if (GetFileAttributesW(wfile.c_str()) != INVALID_FILE_ATTRIBUTES) {
        return dir;
    }
    Str other = PdfOcrDataDirTemp(StrL("eng"));
    return BlFromStr(other);
}

static void BlTessChar(fz_context*, void* arg, int unicode, const char*, const int*, const int*, const int*, int) {
    auto* s = (std::string*)arg;
    if (unicode > 0 && unicode < 128) {
        *s += (char)unicode;
    }
}

static bool gBlTessMissingShown = false;

// Tesseract set to one word of digits; empty if it can't read anything
static std::string BlTesseract(MainWindow* win, const BlGray& img, int psm) {
    std::string dataDir = BlTessDataDir();
    if (dataDir.empty()) {
        BlDebugLog("tesseract: eng.traineddata not found");
        if (!gBlTessMissingShown && win) {
            gBlTessMissingShown = true;
            std::string msg = "番号の読み取りには eng.traineddata が必要です。" + BlFromStr(GetSelfExeDirTemp()) +
                              "\\tessdata フォルダに置いてください";
            ShowTemporaryNotification(win, BlS(msg), 8000);
        }
        return {};
    }
    std::string res;
    fz_context* ctx = fz_new_context(nullptr, nullptr, FZ_STORE_DEFAULT);
    if (!ctx) {
        return {};
    }
    fz_options* opts = nullptr;
    fz_pixmap* pix = nullptr;
    void* api = nullptr;
    fz_var(opts);
    fz_var(pix);
    fz_var(api);
    fz_try(ctx) {
        std::string optStr =
            "tessedit_pageseg_mode=" + std::to_string(psm) + ",tessedit_char_whitelist=0123456789";
        opts = fz_new_options(ctx, optStr.c_str());
        api = ocr_init(ctx, "eng", dataDir.c_str(), opts);
        // the wrapper wants rows of whole 32-bit words
        int w = (img.w + 3) & ~3;
        pix = fz_new_pixmap(ctx, fz_device_gray(ctx), w, img.h, nullptr, 0);
        fz_set_pixmap_resolution(ctx, pix, 300, 300);
        for (int y = 0; y < img.h; y++) {
            u8* row = pix->samples + (size_t)y * pix->stride;
            for (int x = 0; x < w; x++) {
                row[x] = x < img.w ? img.At(x, y) : 255;
            }
        }
        ocr_recognise(ctx, api, pix, BlTessChar, nullptr, &res);
    }
    fz_always(ctx) {
        if (api) {
            ocr_fin(ctx, api);
        }
        fz_drop_pixmap(ctx, pix);
        if (opts) {
            fz_drop_options(ctx, opts);
        }
    }
    fz_catch(ctx) {
        BlDebugLog(std::string("tesseract error: ") + fz_caught_message(ctx));
        res.clear();
    }
    fz_drop_context(ctx);
    return res;
}

static std::string BlDigitsOnly(const std::string& s) {
    std::string res;
    for (char c : s) {
        if (c >= '0' && c <= '9') {
            res += c;
        }
    }
    return res;
}

// The number inside the circle: the ink inside the ring, without anything that
// touches the ring (leader line, ring remnants), cut out tight, large and with
// a margin, read by Tesseract.
static std::string BlReadNumber(MainWindow* win, DisplayModel* dm, int pageNo, PointF c, float r) {
    float ri = r * 0.82f;
    if (!(ri > 0)) {
        return {};
    }
    // about 160 px across the inside
    float zoom = 160.0f / (2 * ri);
    zoom = zoom > 24 ? 24 : (zoom < 0.05f ? 0.05f : zoom);
    RectF rect(c.x - ri, c.y - ri, 2 * ri, 2 * ri);
    BlGray crop;
    if (!BlRenderGray(dm, pageNo, rect, zoom, crop)) {
        BlDebugLog("ocr: render failed");
        return {};
    }
    int t = BlInkThreshold(crop);
    if (gBlDebug) {
        BlSaveBmp(BlSeqName("2_ocr_source"), crop, {});
    }
    if (t < 0) {
        BlDebugLog("ocr: no ink inside the circle");
        return {};
    }
    // ink inside the disk
    double mcx = crop.w / 2.0;
    double mcy = crop.h / 2.0;
    double mr = (crop.w < crop.h ? crop.w : crop.h) / 2.0;
    int w = crop.w;
    int h = crop.h;
    std::vector<u8> ink((size_t)w * h, 0);
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            double dx = x + 0.5 - mcx;
            double dy = y + 0.5 - mcy;
            if ((dx * dx) + (dy * dy) <= mr * mr && crop.At(x, y) <= t) {
                ink[(size_t)y * w + x] = 1;
            }
        }
    }
    // drop the pieces of ink that reach the edge of the disk
    std::vector<int> label((size_t)w * h, 0);
    std::vector<int> stack;
    int nextLabel = 0;
    double edge = mr - 3;
    int minX = w;
    int minY = h;
    int maxX = -1;
    int maxY = -1;
    for (int y0 = 0; y0 < h; y0++) {
        for (int x0 = 0; x0 < w; x0++) {
            size_t i0 = (size_t)y0 * w + x0;
            if (!ink[i0] || label[i0]) {
                continue;
            }
            nextLabel++;
            std::vector<int> comp;
            bool touches = false;
            stack.push_back((int)i0);
            label[i0] = nextLabel;
            while (!stack.empty()) {
                int i = stack.back();
                stack.pop_back();
                comp.push_back(i);
                int x = i % w;
                int y = i / w;
                double dx = x + 0.5 - mcx;
                double dy = y + 0.5 - mcy;
                if ((dx * dx) + (dy * dy) >= edge * edge) {
                    touches = true;
                }
                for (int ny = y - 1; ny <= y + 1; ny++) {
                    for (int nx = x - 1; nx <= x + 1; nx++) {
                        if (nx < 0 || ny < 0 || nx >= w || ny >= h) {
                            continue;
                        }
                        size_t j = (size_t)ny * w + nx;
                        if (ink[j] && !label[j]) {
                            label[j] = nextLabel;
                            stack.push_back((int)j);
                        }
                    }
                }
            }
            for (int i : comp) {
                if (touches) {
                    ink[i] = 0;
                    continue;
                }
                int x = i % w;
                int y = i / w;
                minX = x < minX ? x : minX;
                minY = y < minY ? y : minY;
                maxX = x > maxX ? x : maxX;
                maxY = y > maxY ? y : maxY;
            }
        }
    }
    if (maxX < 0) {
        BlDebugLog("ocr: nothing left inside the ring");
        return {};
    }
    // the digits, scaled to ~48 px tall, on white with a margin
    int bw = maxX - minX + 1;
    int bh = maxY - minY + 1;
    double s = 48.0 / bh;
    s = s > 4 ? 4 : (s < 0.25 ? 0.25 : s);
    int pad = 24;
    BlGray img;
    img.w = (int)lround(bw * s) + (2 * pad);
    img.h = (int)lround(bh * s) + (2 * pad);
    img.px.assign((size_t)img.w * img.h, 255);
    for (int y = 0; y < img.h - (2 * pad); y++) {
        for (int x = 0; x < img.w - (2 * pad); x++) {
            int sx = minX + (int)(x / s);
            int sy = minY + (int)(y / s);
            if (sx <= maxX && sy <= maxY && ink[(size_t)sy * w + sx]) {
                img.px[(size_t)(y + pad) * img.w + (x + pad)] = 0;
            }
        }
    }
    if (gBlDebug) {
        BlSaveBmp(BlSeqName("3_ocr_input"), img, {});
    }
    // one word, then one line, then one character
    std::string raw;
    std::string digits;
    const int psms[] = {8, 7, 10};
    for (int psm : psms) {
        raw = BlTesseract(win, img, psm);
        digits = BlDigitsOnly(raw);
        BlDebugLog("ocr psm " + std::to_string(psm) + ": '" + raw + "'");
        if (!digits.empty()) {
            break;
        }
    }
    return digits;
}

// Fits a circle to the balloon around pt (screen). expectR: a likely radius in
// page units (0 if unknown). Returns false if no balloon was found.
static bool BlDetectBalloon(DisplayModel* dm, int pageNo, Point pt, float expectR, Balloon& b) {
    PointF click = dm->CvtFromScreen(pt, pageNo);
    float rMinPage = BlScreenToPage(dm, pageNo, pt, DpiScale(5));
    float rMaxPage = BlScreenToPage(dm, pageNo, pt, DpiScale(70));
    if (expectR > 0) {
        rMaxPage = expectR * 2.5f > rMaxPage ? expectR * 2.5f : rMaxPage;
        rMinPage = expectR * 0.4f < rMinPage ? expectR * 0.4f : rMinPage;
    }
    if (!(rMaxPage > 0) || !(rMinPage > 0)) {
        return false;
    }
    // the largest radius we look for is 90 px in the image
    float zoom = 90.0f / rMaxPage;
    zoom = zoom > 24 ? 24 : (zoom < 0.02f ? 0.02f : zoom);
    float half = rMaxPage * 2.1f;
    RectF rect(click.x - half, click.y - half, 2 * half, 2 * half);
    BlGray img;
    if (!BlRenderGray(dm, pageNo, rect, zoom, img)) {
        BlDebugLog("detect: render failed");
        return false;
    }
    double sx = img.w / (double)rect.dx;
    double sy = img.h / (double)rect.dy;
    int clickX = (int)lround((click.x - rect.x) * sx);
    int clickY = (int)lround((click.y - rect.y) * sy);
    int rMax = (int)lround(rMaxPage * sx);
    int rMin = (int)lround(rMinPage * sx);
    rMin = rMin < 4 ? 4 : rMin;
    BlCircle c;
    std::string why;
    bool ok = rMax > rMin + 2 && BlFindCircle(img, clickX, clickY, rMin, rMax, c, why);
    char info[200];
    snprintf(info, sizeof(info), "detect: page %d, zoom %.2f, image %dx%d, r %d..%d px, ", pageNo, zoom, img.w, img.h,
             rMin, rMax);
    BlDebugLog(std::string(info) + (ok ? "found" : "not found") + " (" + why + ")" +
               (c.r > 0 ? ", circle " + std::to_string((int)c.cx) + "," + std::to_string((int)c.cy) + " r " +
                              std::to_string((int)c.r)
                        : std::string()));
    if (gBlDebug) {
        std::vector<BlMark> marks;
        marks.push_back(BlMark{(double)clickX, (double)clickY, 0, 0, 0, 255});
        if (c.r > 0) {
            marks.push_back(BlMark{c.cx, c.cy, c.r, (u8)(ok ? 255 : 255), (u8)(ok ? 0 : 160), 0});
        }
        BlSaveBmp(BlSeqName("1_detect"), img, marks);
    }
    if (!ok) {
        return false;
    }
    b.pageNo = pageNo;
    b.x = (float)(rect.x + (c.cx + 0.5) / sx);
    b.y = (float)(rect.y + (c.cy + 0.5) / sy);
    // a little larger, so the whole ring is inside the hit area
    b.r = (float)((c.r + 1.5) / sx);
    return true;
}

void BalloonPanel::RefitSelected(VirtMouseEvent*) {
    EnsureDoc();
    DisplayModel* dm = win ? win->AsFixed() : nullptr;
    if (!dm || selected < 0 || selected >= (int)balloons.size()) {
        if (win) {
            ShowTemporaryNotification(win, StrL("編集モードで円をクリックして選んでから押してください"), 2500);
        }
        return;
    }
    Balloon& cur = balloons[selected];
    if (!dm->ValidPageNo(cur.pageNo)) {
        return;
    }
    gBlDebug = debugSave->IsChecked();
    gBlDebugSeq++;
    HCURSOR prev = SetCursor(LoadCursorW(nullptr, IDC_WAIT));
    Point pt = BlCenterOnScreen(dm, cur);
    Balloon found;
    bool ok = BlDetectBalloon(dm, cur.pageNo, pt, cur.r, found);
    if (ok) {
        cur.x = found.x;
        cur.y = found.y;
        cur.r = found.r;
        lastRadius = found.r;
    }
    if (autoRead->IsChecked()) {
        std::string no = BlReadNumber(win, dm, cur.pageNo, PointF(cur.x, cur.y), cur.r);
        if (!no.empty()) {
            cur.no = no;
        }
    }
    Save();
    SetCursor(prev);
    win->RedrawCanvas();
    if (!ok) {
        ShowTemporaryNotification(win, StrL("この位置では風船の円を見つけられませんでした"), 2500);
    }
}

void BalloonPanel::OpenDebugFolder(VirtMouseEvent*) {
    std::string dir = BlDebugDir();
    if (dir.empty()) {
        return;
    }
    std::wstring w = BlToWide(dir);
    ShellExecuteW(nullptr, L"open", w.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

//--- the "準備" (preparation) list
//
// In hover mode a balloon dragged onto the toolbox button (or the "準備" text
// next to it) adds its text to the list, or adds 1 to its quantity. Clicking
// the button folds the list out under it; there each line has ◁ quantity ▷ to
// change the quantity and a trash can to remove the line, and "すべて消す"
// clears it. Folding the list away keeps it. One list per main window, kept
// across tabs, not saved to disk.

struct BlPrepItem {
    std::string text;
    int qty = 1;
};

struct BlPrep {
    MainWindow* win = nullptr;
    std::vector<BlPrepItem> items;
    HWND popup = nullptr;
    HFONT font = nullptr;
    int scroll = 0; // first visible row
};

static std::vector<BlPrep*> gBlPreps;

static BlPrep* BlFindPrep(MainWindow* win, bool create) {
    for (BlPrep* p : gBlPreps) {
        if (p->win == win) {
            return p;
        }
    }
    if (!create || !win) {
        return nullptr;
    }
    auto* p = new BlPrep();
    p->win = win;
    gBlPreps.push_back(p);
    return p;
}

constexpr int kBlPrepWidth = 380;
constexpr int kBlPrepPad = 8;
constexpr int kBlPrepRowDy = 28;
constexpr int kBlPrepMaxRows = 14;

// rects of the parts of the list, in client coordinates
struct BlPrepLayout {
    Rect header;
    Rect empty;
    std::vector<Rect> minus;
    std::vector<Rect> qty;
    std::vector<Rect> plus;
    std::vector<Rect> text;
    std::vector<Rect> trash;
    std::vector<int> itemIdx;
    Rect clearAll;
    int dx = 0;
    int dy = 0;
};

static BlPrepLayout BlLayoutPrep(BlPrep* prep) {
    BlPrepLayout l;
    int pad = DpiScale(kBlPrepPad);
    int rowDy = DpiScale(kBlPrepRowDy);
    l.dx = DpiScale(kBlPrepWidth);
    int y = pad;
    l.header = Rect{pad, y, l.dx - (2 * pad), rowDy};
    y += rowDy;
    int n = (int)prep->items.size();
    int maxScroll = n > kBlPrepMaxRows ? n - kBlPrepMaxRows : 0;
    prep->scroll = prep->scroll > maxScroll ? maxScroll : (prep->scroll < 0 ? 0 : prep->scroll);
    if (n == 0) {
        l.empty = Rect{pad, y, l.dx - (2 * pad), rowDy * 2};
        y += rowDy * 2;
    }
    int shown = n < kBlPrepMaxRows ? n : kBlPrepMaxRows;
    int btn = DpiScale(22);
    for (int k = 0; k < shown; k++) {
        int i = prep->scroll + k;
        int x = pad;
        int cy = y + (rowDy - btn) / 2;
        l.minus.push_back(Rect{x, cy, btn, btn});
        x += btn;
        l.qty.push_back(Rect{x, y, DpiScale(34), rowDy});
        x += DpiScale(34);
        l.plus.push_back(Rect{x, cy, btn, btn});
        x += btn + DpiScale(8);
        int trashX = l.dx - pad - btn;
        l.text.push_back(Rect{x, y, trashX - DpiScale(6) - x, rowDy});
        l.trash.push_back(Rect{trashX, cy, btn, btn});
        l.itemIdx.push_back(i);
        y += rowDy;
    }
    y += DpiScale(4);
    int bw = DpiScale(96);
    l.clearAll = Rect{l.dx - pad - bw, y, bw, rowDy};
    y += rowDy + pad;
    l.dy = y;
    return l;
}

static bool BlInRect(const Rect& r, int x, int y) {
    return r.dx > 0 && x >= r.x && x < r.x + r.dx && y >= r.y && y < r.y + r.dy;
}

static RECT BlToRECT(const Rect& r) {
    return RECT{r.x, r.y, r.x + r.dx, r.y + r.dy};
}

static void BlDrawTriangle(HDC hdc, const Rect& r, bool pointLeft, COLORREF col) {
    int m = r.dx / 4;
    POINT pts[3];
    if (pointLeft) {
        pts[0] = {r.x + m, r.y + (r.dy / 2)};
        pts[1] = {r.x + r.dx - m, r.y + m};
        pts[2] = {r.x + r.dx - m, r.y + r.dy - m};
    } else {
        pts[0] = {r.x + r.dx - m, r.y + (r.dy / 2)};
        pts[1] = {r.x + m, r.y + m};
        pts[2] = {r.x + m, r.y + r.dy - m};
    }
    HPEN pen = CreatePen(PS_SOLID, 1, col);
    HGDIOBJ oldPen = SelectObject(hdc, pen);
    HGDIOBJ oldBrush = SelectObject(hdc, GetStockObject(NULL_BRUSH));
    Polygon(hdc, pts, 3);
    SelectObject(hdc, oldBrush);
    SelectObject(hdc, oldPen);
    DeleteObject(pen);
}

static void BlDrawTrash(HDC hdc, const Rect& r, COLORREF col) {
    HPEN pen = CreatePen(PS_SOLID, DpiScale(1) > 1 ? 2 : 1, col);
    HGDIOBJ oldPen = SelectObject(hdc, pen);
    HGDIOBJ oldBrush = SelectObject(hdc, GetStockObject(NULL_BRUSH));
    int x0 = r.x + r.dx / 4;
    int x1 = r.x + r.dx - r.dx / 4;
    int top = r.y + r.dy / 4;
    // lid and handle
    MoveToEx(hdc, r.x + r.dx / 6, top, nullptr);
    LineTo(hdc, r.x + r.dx - r.dx / 6, top);
    Rectangle(hdc, r.x + (r.dx * 2) / 5, r.y + r.dy / 8, r.x + (r.dx * 3) / 5 + 1, top + 1);
    // can with two grooves
    Rectangle(hdc, x0, top + 2, x1 + 1, r.y + r.dy - r.dy / 8);
    int gy0 = top + r.dy / 6;
    int gy1 = r.y + r.dy - r.dy / 4;
    MoveToEx(hdc, r.x + (r.dx * 5) / 12, gy0, nullptr);
    LineTo(hdc, r.x + (r.dx * 5) / 12, gy1);
    MoveToEx(hdc, r.x + (r.dx * 7) / 12, gy0, nullptr);
    LineTo(hdc, r.x + (r.dx * 7) / 12, gy1);
    SelectObject(hdc, oldBrush);
    SelectObject(hdc, oldPen);
    DeleteObject(pen);
}

static std::wstring BlOneLine(const std::string& s) {
    std::string t;
    for (char c : s) {
        if (c == '\n') {
            t += " / ";
        } else if (c != '\r') {
            t += c;
        }
    }
    return BlToWide(t);
}

static void BlPaintPrep(BlPrep* prep, HDC hdc) {
    RECT rc{};
    GetClientRect(prep->popup, &rc);
    COLORREF bg = GetSysColor(COLOR_WINDOW);
    COLORREF fg = GetSysColor(COLOR_WINDOWTEXT);
    COLORREF muted = GetSysColor(COLOR_GRAYTEXT);
    HBRUSH bgBrush = CreateSolidBrush(bg);
    FillRect(hdc, &rc, bgBrush);
    DeleteObject(bgBrush);
    HGDIOBJ oldFont = SelectObject(hdc, prep->font);
    SetBkMode(hdc, TRANSPARENT);
    BlPrepLayout l = BlLayoutPrep(prep);

    int total = 0;
    for (const BlPrepItem& it : prep->items) {
        total += it.qty;
    }
    std::wstring head = L"準備リスト（" + std::to_wstring(prep->items.size()) + L"件・合計" + std::to_wstring(total) + L"）";
    if ((int)prep->items.size() > kBlPrepMaxRows) {
        head += L"  ホイールでスクロール";
    }
    SetTextColor(hdc, muted);
    RECT r = BlToRECT(l.header);
    DrawTextW(hdc, head.c_str(), (int)head.size(), &r, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
    if (prep->items.empty()) {
        const wchar_t* msg = L"風船ホバー表示中に、風船をこのボタンへドラッグすると追加されます。";
        r = BlToRECT(l.empty);
        DrawTextW(hdc, msg, -1, &r, DT_LEFT | DT_WORDBREAK);
    }
    // a thin line between the rows
    HPEN linePen = CreatePen(PS_SOLID, 1, GetSysColor(COLOR_3DLIGHT));
    for (size_t k = 0; k < l.itemIdx.size(); k++) {
        const BlPrepItem& it = prep->items[l.itemIdx[k]];
        BlDrawTriangle(hdc, l.minus[k], true, it.qty > 1 ? fg : muted);
        BlDrawTriangle(hdc, l.plus[k], false, fg);
        std::wstring q = std::to_wstring(it.qty);
        SetTextColor(hdc, fg);
        r = BlToRECT(l.qty[k]);
        DrawTextW(hdc, q.c_str(), (int)q.size(), &r, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        std::wstring t = BlOneLine(it.text);
        r = BlToRECT(l.text[k]);
        DrawTextW(hdc, t.c_str(), (int)t.size(), &r, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
        BlDrawTrash(hdc, l.trash[k], fg);
        HGDIOBJ op = SelectObject(hdc, linePen);
        int ly = l.text[k].y + l.text[k].dy - 1;
        MoveToEx(hdc, DpiScale(kBlPrepPad), ly, nullptr);
        LineTo(hdc, l.dx - DpiScale(kBlPrepPad), ly);
        SelectObject(hdc, op);
    }
    DeleteObject(linePen);
    // "すべて消す"
    bool any = !prep->items.empty();
    HPEN bp = CreatePen(PS_SOLID, 1, any ? fg : muted);
    HGDIOBJ op = SelectObject(hdc, bp);
    HGDIOBJ ob = SelectObject(hdc, GetStockObject(NULL_BRUSH));
    r = BlToRECT(l.clearAll);
    RoundRect(hdc, r.left, r.top + DpiScale(2), r.right, r.bottom - DpiScale(2), DpiScale(6), DpiScale(6));
    SelectObject(hdc, ob);
    SelectObject(hdc, op);
    DeleteObject(bp);
    SetTextColor(hdc, any ? fg : muted);
    DrawTextW(hdc, L"すべて消す", -1, &r, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    SelectObject(hdc, oldFont);
}

static void BlPositionPrep(BlPrep* prep);

static void BlPrepChanged(BlPrep* prep) {
    if (prep->popup && IsWindowVisible(prep->popup)) {
        BlPositionPrep(prep);
        InvalidateRect(prep->popup, nullptr, TRUE);
    }
}

static void BlPrepClick(BlPrep* prep, int x, int y) {
    BlPrepLayout l = BlLayoutPrep(prep);
    for (size_t k = 0; k < l.itemIdx.size(); k++) {
        int i = l.itemIdx[k];
        if (BlInRect(l.minus[k], x, y)) {
            if (prep->items[i].qty > 1) {
                prep->items[i].qty--;
            }
            BlPrepChanged(prep);
            return;
        }
        if (BlInRect(l.plus[k], x, y)) {
            prep->items[i].qty++;
            BlPrepChanged(prep);
            return;
        }
        if (BlInRect(l.trash[k], x, y)) {
            prep->items.erase(prep->items.begin() + i);
            BlPrepChanged(prep);
            return;
        }
    }
    if (BlInRect(l.clearAll, x, y) && !prep->items.empty()) {
        prep->items.clear();
        prep->scroll = 0;
        BlPrepChanged(prep);
    }
}

static LRESULT CALLBACK BlPrepWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto* prep = (BlPrep*)GetWindowLongPtrW(hwnd, GWLP_USERDATA);
    switch (msg) {
        case WM_NCCREATE: {
            auto* cs = (CREATESTRUCTW*)lp;
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, (LONG_PTR)cs->lpCreateParams);
            break;
        }
        case WM_MOUSEACTIVATE:
            // clicks work without taking the focus from the document
            return MA_NOACTIVATE;
        case WM_PAINT: {
            PAINTSTRUCT ps;
            HDC hdc = BeginPaint(hwnd, &ps);
            if (prep) {
                // double-buffered: no flicker when the quantities change
                RECT rc{};
                GetClientRect(hwnd, &rc);
                HDC mem = CreateCompatibleDC(hdc);
                HBITMAP bmp = CreateCompatibleBitmap(hdc, rc.right, rc.bottom);
                HGDIOBJ old = SelectObject(mem, bmp);
                BlPaintPrep(prep, mem);
                BitBlt(hdc, 0, 0, rc.right, rc.bottom, mem, 0, 0, SRCCOPY);
                SelectObject(mem, old);
                DeleteObject(bmp);
                DeleteDC(mem);
            }
            EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_ERASEBKGND:
            return 1;
        case WM_LBUTTONDOWN:
        case WM_LBUTTONDBLCLK:
            if (prep) {
                BlPrepClick(prep, (short)LOWORD(lp), (short)HIWORD(lp));
            }
            return 0;
        case WM_MOUSEWHEEL:
            if (prep) {
                int delta = GET_WHEEL_DELTA_WPARAM(wp);
                prep->scroll += delta > 0 ? -2 : 2;
                BlPrepChanged(prep);
            }
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

static const wchar_t* kBlPrepClass = L"SumatraBalloonPrepList";

static bool BlCreatePrepPopup(BlPrep* prep) {
    static bool registered = false;
    HINSTANCE inst = GetModuleHandleW(nullptr);
    if (!registered) {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.style = CS_DBLCLKS | CS_DROPSHADOW;
        wc.lpfnWndProc = BlPrepWndProc;
        wc.hInstance = inst;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = kBlPrepClass;
        registered = RegisterClassExW(&wc) != 0;
        if (!registered) {
            return false;
        }
    }
    if (!prep->font) {
        NONCLIENTMETRICSW ncm{};
        ncm.cbSize = sizeof(ncm);
        SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(ncm), &ncm, 0);
        prep->font = CreateFontIndirectW(&ncm.lfMessageFont);
    }
    prep->popup = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, kBlPrepClass, L"準備", WS_POPUP | WS_BORDER, 0,
                                  0, 10, 10, prep->win->hwndFrame, nullptr, inst, prep);
    return prep->popup != nullptr;
}

// the screen rect of the toolbox button and the "準備" text, or empty when the
// toolbar is hidden
static Rect BlPrepButtonRect(MainWindow* win) {
    return GetToolbarCmdScreenRect(win, CmdBalloonPrep);
}

static void BlPositionPrep(BlPrep* prep) {
    BlPrepLayout l = BlLayoutPrep(prep);
    Rect btn = BlPrepButtonRect(prep->win);
    int x = btn.x;
    int y = btn.y + btn.dy;
    if (btn.IsEmpty()) {
        RECT fr{};
        GetWindowRect(prep->win->hwndFrame, &fr);
        x = fr.right - l.dx - DpiScale(24);
        y = fr.top + DpiScale(80);
    }
    // stay on the monitor
    POINT pt{x, y};
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (GetMonitorInfoW(MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST), &mi)) {
        RECT wa = mi.rcWork;
        int w = l.dx + 2;
        if (x + w > wa.right) {
            x = wa.right - w;
        }
        x = x < wa.left ? wa.left : x;
    }
    SetWindowPos(prep->popup, nullptr, x, y, l.dx + 2, l.dy + 2, SWP_NOZORDER | SWP_NOACTIVATE);
}

void ToggleBalloonPrep(MainWindow* win) {
    BlPrep* prep = BlFindPrep(win, true);
    if (!prep) {
        return;
    }
    if (prep->popup && IsWindowVisible(prep->popup)) {
        ShowWindow(prep->popup, SW_HIDE);
        ToolbarUpdateStateForWindow(win, false);
        return;
    }
    if (!prep->popup && !BlCreatePrepPopup(prep)) {
        return;
    }
    BlPositionPrep(prep);
    ShowWindow(prep->popup, SW_SHOWNOACTIVATE);
    InvalidateRect(prep->popup, nullptr, TRUE);
    ToolbarUpdateStateForWindow(win, false);
}

bool BalloonPrepIsOpen(MainWindow* win) {
    BlPrep* prep = BlFindPrep(win, false);
    return prep && prep->popup && IsWindowVisible(prep->popup);
}

static void BlAddToPrep(MainWindow* win, const std::string& text) {
    BlPrep* prep = BlFindPrep(win, true);
    if (!prep || text.empty()) {
        return;
    }
    int qty = 1;
    bool found = false;
    for (BlPrepItem& it : prep->items) {
        if (it.text == text) {
            it.qty++;
            qty = it.qty;
            found = true;
            break;
        }
    }
    if (!found) {
        prep->items.push_back(BlPrepItem{text, 1});
        // show the new line
        int n = (int)prep->items.size();
        prep->scroll = n > kBlPrepMaxRows ? n - kBlPrepMaxRows : 0;
    }
    BlPrepChanged(prep);
    std::wstring one = BlOneLine(text);
    std::string msg = "準備に追加: " + BlToUtf8(one) + "（数量 " + std::to_string(qty) + "）";
    ShowTemporaryNotification(win, BlS(msg), 2000);
}

static void BlDeletePrep(MainWindow* win) {
    for (size_t i = 0; i < gBlPreps.size(); i++) {
        BlPrep* prep = gBlPreps[i];
        if (prep->win != win) {
            continue;
        }
        if (prep->popup) {
            DestroyWindow(prep->popup);
        }
        if (prep->font) {
            DeleteObject(prep->font);
        }
        delete prep;
        gBlPreps.erase(gBlPreps.begin() + i);
        return;
    }
}

static bool BlOverPrepButton(MainWindow* win) {
    Rect r = BlPrepButtonRect(win);
    POINT cp{};
    GetCursorPos(&cp);
    return !r.IsEmpty() && cp.x >= r.x && cp.x < r.x + r.dx && cp.y >= r.y && cp.y < r.y + r.dy;
}

//--- mouse on the canvas

static void BlCreateBalloonAt(BalloonPanel* p, DisplayModel* dm, Point pt) {
    int pageNo = dm->GetPageNoByPoint(pt);
    if (pageNo < 1 || !dm->ValidPageNo(pageNo)) {
        return;
    }
    Balloon b;
    b.pageNo = pageNo;
    PointF c = dm->CvtFromScreen(pt, pageNo);
    b.x = c.x;
    b.y = c.y;
    b.r = p->lastRadius > 0 ? p->lastRadius : BlScreenToPage(dm, pageNo, pt, DpiScale(14));
    if (!(b.r > 0)) {
        return;
    }
    b.no = p->NextNumber();
    bool needPrompt = true;
    gBlDebug = p->debugSave->IsChecked();
    gBlDebugSeq++;
    HCURSOR prev = SetCursor(LoadCursorW(nullptr, IDC_WAIT));
    if (p->autoFit->IsChecked()) {
        Balloon found;
        if (BlDetectBalloon(dm, pageNo, pt, p->lastRadius, found)) {
            b.x = found.x;
            b.y = found.y;
            b.r = found.r;
            p->lastRadius = found.r;
        } else {
            ShowTemporaryNotification(p->win, StrL("風船の円を見つけられなかったので、標準の大きさで置きました"), 2500);
        }
    }
    if (p->autoRead->IsChecked()) {
        std::string no = BlReadNumber(p->win, dm, pageNo, PointF(b.x, b.y), b.r);
        if (!no.empty()) {
            b.no = no;
            needPrompt = false;
        }
    }
    SetCursor(prev);
    p->balloons.push_back(b);
    p->selected = (int)p->balloons.size() - 1;
    p->Save();
    p->win->RedrawCanvas();
    if (needPrompt) {
        BlPromptNumber(p, p->selected);
    }
}

static std::string BlPrepTextFor(BalloonPanel* p, int idx) {
    const Balloon& b = p->balloons[idx];
    const std::string* text = p->FindText(b.no);
    return text && !text->empty() ? *text : "No." + b.no;
}

bool BalloonOnLeftDown(MainWindow* win, Point pt, WPARAM key) {
    auto* p = win->balloonPanel;
    if (p) {
        p->EnsureDoc();
    }
    if (p && p->mode == BalloonMode::Hover) {
        DisplayModel* hdm = win->AsFixed();
        int idx = hdm ? BlHitTest(p, hdm, pt, false, nullptr) : -1;
        if (idx < 0) {
            return false;
        }
        // a press on a circle may become a drag to the "準備" button
        p->hoverPress = true;
        p->hoverDragging = false;
        p->hoverIdx = idx;
        p->hoverDown = pt;
        SetCapture(win->hwndCanvas);
        return true;
    }
    if (!p || p->mode != BalloonMode::Edit) {
        return false;
    }
    DisplayModel* dm = win->AsFixed();
    if (!dm) {
        return true;
    }
    HwndSetFocus(win->hwndFrame);
    bool onRim = false;
    int idx = BlHitTest(p, dm, pt, true, &onRim);
    if (key & MK_CONTROL) {
        if (idx >= 0) {
            p->balloons.erase(p->balloons.begin() + idx);
            p->selected = -1;
            p->Save();
            win->RedrawCanvas();
        }
        return true;
    }
    p->pressed = true;
    p->moved = false;
    p->downPt = pt;
    p->dragIdx = idx;
    if (idx >= 0) {
        p->selected = idx;
        p->dragOrig = p->balloons[idx];
        p->drag = onRim ? BalloonDrag::Resize : BalloonDrag::Move;
    } else {
        p->drag = BalloonDrag::None;
    }
    SetCapture(win->hwndCanvas);
    win->RedrawCanvas();
    return true;
}

bool BalloonOnMouseMove(MainWindow* win, Point pt, WPARAM key) {
    auto* p = win->balloonPanel;
    if (p) {
        p->EnsureDoc();
    }
    if (!p || p->mode == BalloonMode::View || (key & (MK_RBUTTON | MK_MBUTTON))) {
        return false;
    }
    DisplayModel* dm = win->AsFixed();
    if (!dm) {
        return false;
    }
    if (p->mode == BalloonMode::Hover && p->hoverPress) {
        int mdx = pt.x - p->hoverDown.x;
        int mdy = pt.y - p->hoverDown.y;
        if (abs(mdx) > DpiScale(4) || abs(mdy) > DpiScale(4)) {
            p->hoverDragging = true;
        }
        if (p->hoverDragging) {
            SetCursor(LoadCursorW(nullptr, BlOverPrepButton(win) ? IDC_HAND : IDC_ARROW));
            win->RedrawCanvas();
        }
        return true;
    }
    if (p->mode == BalloonMode::Hover) {
        int idx = BlHitTest(p, dm, pt, false, nullptr);
        // the tooltip follows the mouse, so redraw while over a circle
        if (idx >= 0 || idx != p->lastHover) {
            win->RedrawCanvas();
        }
        p->lastHover = idx;
        return false;
    }
    if (!p->pressed) {
        return true;
    }
    int dx = pt.x - p->downPt.x;
    int dy = pt.y - p->downPt.y;
    if (abs(dx) > DpiScale(3) || abs(dy) > DpiScale(3)) {
        p->moved = true;
    }
    if (p->dragIdx < 0 || p->dragIdx >= (int)p->balloons.size() || !p->moved) {
        return true;
    }
    Balloon& b = p->balloons[p->dragIdx];
    if (p->drag == BalloonDrag::Move) {
        PointF a = dm->CvtFromScreen(p->downPt, b.pageNo);
        PointF c = dm->CvtFromScreen(pt, b.pageNo);
        b.x = p->dragOrig.x + (c.x - a.x);
        b.y = p->dragOrig.y + (c.y - a.y);
    } else if (p->drag == BalloonDrag::Resize) {
        PointF c = dm->CvtFromScreen(pt, b.pageNo);
        double ex = (double)c.x - b.x;
        double ey = (double)c.y - b.y;
        float r = (float)sqrt((ex * ex) + (ey * ey));
        float minR = BlScreenToPage(dm, b.pageNo, pt, DpiScale(4));
        b.r = r > minR ? r : minR;
        p->lastRadius = b.r;
    }
    win->RedrawCanvas();
    return true;
}

bool BalloonOnLeftUp(MainWindow* win, Point pt) {
    auto* p = win->balloonPanel;
    if (p) {
        p->EnsureDoc();
    }
    if (p && p->hoverPress) {
        bool drop = p->hoverDragging && BlOverPrepButton(win);
        int idx = p->hoverIdx;
        p->CancelPress();
        if (drop && idx >= 0 && idx < (int)p->balloons.size()) {
            BlAddToPrep(win, BlPrepTextFor(p, idx));
        }
        return true;
    }
    if (!p || p->mode != BalloonMode::Edit) {
        return false;
    }
    if (!p->pressed) {
        return true;
    }
    p->pressed = false;
    ReleaseCapture();
    DisplayModel* dm = win->AsFixed();
    if (p->dragIdx >= 0) {
        if (p->moved) {
            p->Save();
        }
        p->drag = BalloonDrag::None;
        win->RedrawCanvas();
        return true;
    }
    if (!p->moved && dm) {
        BlCreateBalloonAt(p, dm, pt);
    }
    return true;
}

bool BalloonOnDblClk(MainWindow* win, Point pt, WPARAM key) {
    auto* p = win->balloonPanel;
    if (p) {
        p->EnsureDoc();
    }
    if (!p || p->mode == BalloonMode::View) {
        return false;
    }
    DisplayModel* dm = win->AsFixed();
    if (!dm) {
        return false;
    }
    if (p->mode == BalloonMode::Edit) {
        if (key & MK_CONTROL) {
            return true;
        }
        int idx = BlHitTest(p, dm, pt, true, nullptr);
        if (idx >= 0) {
            p->selected = idx;
            win->RedrawCanvas();
            BlPromptNumber(p, idx);
        }
        return true;
    }
    // hover mode: a double-click will open the file of the balloon (not yet)
    return false;
}

bool BalloonOnSetCursor(MainWindow* win) {
    auto* p = win->balloonPanel;
    if (p) {
        p->EnsureDoc();
    }
    if (!p || p->mode != BalloonMode::Edit || win->mouseAction != MouseAction::None) {
        return false;
    }
    DisplayModel* dm = win->AsFixed();
    if (!dm) {
        return false;
    }
    LPCWSTR cur = IDC_CROSS;
    if (p->pressed && p->dragIdx >= 0) {
        cur = p->drag == BalloonDrag::Resize ? IDC_SIZENWSE : IDC_SIZEALL;
    } else {
        POINT cp{};
        GetCursorPos(&cp);
        ScreenToClient(win->hwndCanvas, &cp);
        bool onRim = false;
        int idx = BlHitTest(p, dm, Point{cp.x, cp.y}, true, &onRim);
        if (idx >= 0) {
            cur = onRim ? IDC_SIZENWSE : IDC_SIZEALL;
        }
    }
    SetCursor(LoadCursorW(nullptr, cur));
    return true;
}

//--- drawing

constexpr Color kColBalloon = MkRgb(230, 110, 0);
constexpr Color kColBalloonSel = MkRgb(0, 110, 220);

static void BlDrawCircleOutline(Gfx* gfx, Point c, double r, Color col, float thickness, u8 alpha = 255) {
    int n = (int)(r / 2);
    n = n < 24 ? 24 : (n > 120 ? 120 : n);
    Point prev{c.x + (int)lround(r), c.y};
    for (int i = 1; i <= n; i++) {
        double t = 2 * M_PI * i / n;
        Point cur{c.x + (int)lround(r * cos(t)), c.y + (int)lround(r * sin(t))};
        gfx->DrawLineAA(prev, cur, col, thickness, alpha);
        prev = cur;
    }
}

static Rect BlCircleRect(Point c, double r) {
    int ri = (int)lround(r);
    return Rect{c.x - ri, c.y - ri, 2 * ri, 2 * ri};
}

static void BlDrawNumberLabel(Gfx* gfx, PlatformFont* font, const std::string& no, Point at, Color col) {
    Str s = BlS(no);
    if (len(s) == 0) {
        s = StrL("?");
    }
    Size sz = gfx->MeasureText(s, font);
    int pad = DpiScale(2);
    Rect r{at.x, at.y - sz.dy - (2 * pad), sz.dx + (2 * pad), sz.dy + (2 * pad)};
    gfx->FillRoundedRect(r, DpiScale(3), MkRgb(255, 255, 255), col);
    gfx->DrawText(s, r, gfxTextCenter | gfxTextVCenter, font, col);
}

static void BlDrawTooltip(Gfx* gfx, PlatformFont* font, Rect client, Point pt, const std::string& no,
                        const std::string* text) {
    std::vector<std::string> lines;
    lines.push_back("No. " + no);
    if (text && !text->empty()) {
        for (const std::string& l : BlSplitLines(*text)) {
            lines.push_back(l);
        }
    } else {
        lines.push_back("（文字が未登録です）");
    }
    int pad = DpiScale(6);
    int w = 0;
    std::vector<int> hs;
    for (const std::string& l : lines) {
        Str s = l.empty() ? StrL(" ") : BlS(l);
        Size sz = gfx->MeasureText(s, font);
        w = sz.dx > w ? sz.dx : w;
        hs.push_back(sz.dy);
    }
    int h = 0;
    for (int v : hs) {
        h += v;
    }
    Rect box{0, 0, w + (2 * pad), h + (2 * pad)};
    box.x = pt.x + DpiScale(16);
    box.y = pt.y + DpiScale(18);
    if (box.x + box.dx > client.x + client.dx) {
        box.x = pt.x - box.dx - DpiScale(8);
    }
    if (box.y + box.dy > client.y + client.dy) {
        box.y = pt.y - box.dy - DpiScale(8);
    }
    box.x = box.x < client.x ? client.x : box.x;
    box.y = box.y < client.y ? client.y : box.y;
    gfx->FillRoundedRect(box, DpiScale(4), MkRgb(255, 255, 225), MkRgb(110, 110, 110));
    int y = box.y + pad;
    for (size_t i = 0; i < lines.size(); i++) {
        Str s = lines[i].empty() ? StrL(" ") : BlS(lines[i]);
        Color col = i == 0 ? MkRgb(90, 90, 90) : MkRgb(0, 0, 0);
        Rect lr{box.x + pad, y, w, hs[i]};
        gfx->DrawText(s, lr, gfxTextLeft | gfxTextSingleLine | gfxTextNoClip, font, col);
        y += hs[i];
    }
}

void PaintBalloons(MainWindow* win, Gfx* gfx) {
    auto* p = win->balloonPanel;
    if (p) {
        p->EnsureDoc();
    }
    DisplayModel* dm = win->AsFixed();
    if (!p || !dm || p->mode == BalloonMode::View) {
        return;
    }
    PlatformFont* font = GetAppFont();
    if (p->mode == BalloonMode::Edit) {
        for (int i = 0; i < (int)p->balloons.size(); i++) {
            const Balloon& b = p->balloons[i];
            if (!dm->ValidPageNo(b.pageNo) || !dm->PageVisible(b.pageNo)) {
                continue;
            }
            Point c = BlCenterOnScreen(dm, b);
            double r = BlRadiusOnScreen(dm, b);
            bool sel = i == p->selected;
            Color col = sel ? kColBalloonSel : kColBalloon;
            gfx->FillEllipse(BlCircleRect(c, r), col, 40);
            BlDrawCircleOutline(gfx, c, r, col, sel ? 2.5f : 1.5f);
            int off = (int)lround(r * 0.72);
            BlDrawNumberLabel(gfx, font, b.no, Point{c.x + off, c.y - off}, col);
        }
        return;
    }

    // hover: the circle under the mouse and its text; while dragging, the
    // text of the dragged circle goes with the mouse
    if (p->hoverDragging && p->hoverIdx >= 0 && p->hoverIdx < (int)p->balloons.size()) {
        POINT dp{};
        GetCursorPos(&dp);
        ScreenToClient(win->hwndCanvas, &dp);
        RECT drc{};
        GetClientRect(win->hwndCanvas, &drc);
        Rect dclient{drc.left, drc.top, drc.right - drc.left, drc.bottom - drc.top};
        std::string label = BlPrepTextFor(p, p->hoverIdx) + "\n→ ツールバーの「準備」へ";
        BlDrawTooltip(gfx, font, dclient, Point{dp.x, dp.y}, p->balloons[p->hoverIdx].no, &label);
        return;
    }
    POINT cp{};
    GetCursorPos(&cp);
    ScreenToClient(win->hwndCanvas, &cp);
    RECT rc{};
    GetClientRect(win->hwndCanvas, &rc);
    Point pt{cp.x, cp.y};
    if (pt.x < rc.left || pt.y < rc.top || pt.x >= rc.right || pt.y >= rc.bottom) {
        return;
    }
    int idx = BlHitTest(p, dm, pt, false, nullptr);
    if (idx < 0) {
        return;
    }
    const Balloon& b = p->balloons[idx];
    Point c = BlCenterOnScreen(dm, b);
    double r = BlRadiusOnScreen(dm, b);
    gfx->FillEllipse(BlCircleRect(c, r), kColBalloonSel, 50);
    BlDrawCircleOutline(gfx, c, r, kColBalloonSel, 2.0f);
    Rect client{rc.left, rc.top, rc.right - rc.left, rc.bottom - rc.top};
    BlDrawTooltip(gfx, font, client, pt, b.no, p->FindText(b.no));
}
