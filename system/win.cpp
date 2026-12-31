// The Windows side of Platelet. Window calls run on the window's own thread. Anything that answers
// later posts an event and wakes the window, so an idle app stays asleep.
#include <algorithm>
#include <windows.h>
#include <windowsx.h>
#include <winioctl.h>
#include <commctrl.h>
#include <commoncontrols.h>
#include <dbt.h>
#include <dwmapi.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <shlwapi.h>
#include <bcrypt.h>
#include <urlmon.h>
#include <atomic>
#include <cstdint>
#include <deque>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#pragma comment(lib, "advapi32")
#pragma comment(lib, "bcrypt")
#pragma comment(lib, "comctl32")
#pragma comment(lib, "dwmapi")
#pragma comment(lib, "gdi32")
#pragma comment(lib, "ole32")
#pragma comment(lib, "shell32")
#pragma comment(lib, "shlwapi")
#pragma comment(lib, "urlmon")
#pragma comment(lib, "user32")
#pragma comment(lib, "uuid")
#pragma comment(lib, "version")

extern "C" {
void blood_win_wake_ui(void);
uint32_t blood_win_set_titlebar(void *hwnd, float height, uint32_t flags, const float *rects, uint32_t count);
// Tests have no window to wake.
void plat_no_wake(void) {}
uint32_t plat_no_titlebar(void *, float, uint32_t, const float *, uint32_t) { return 0; }
}
#pragma comment(linker, "/alternatename:blood_win_wake_ui=plat_no_wake")
#pragma comment(linker, "/alternatename:blood_win_set_titlebar=plat_no_titlebar")

enum { EV_COMMAND = 1, EV_CONTEXT, EV_DRAG_ENDED = 4, EV_CHANGED, EV_LOOK, EV_PICKED, EV_ANSWER, EV_CONTAINER = 10, EV_MOUNTS, EV_LATEST, EV_INSTALLED };
enum { GO_BACK = 2001, GO_FORWARD };

struct Event { int64_t kind = 0, a = 0, b = 0; double x = 0, y = 0; std::string text = {}; };

static std::mutex g_lock;
static std::deque<Event> g_events;
static std::atomic<bool> g_news;
static std::string g_text;
static HWND g_window;
static WNDPROC g_toolkit;
static const wchar_t KEY[] = L"Software\\Platelet";

// COM, kept small: a counted pointer.
template <class T> struct Com {
    T *p = nullptr;
    Com() = default;
    Com(const Com &o) : p(o.p) { if (p) p->AddRef(); }
    Com &operator=(Com o) { std::swap(p, o.p); return *this; }
    ~Com() { if (p) p->Release(); }
    T *operator->() const { return p; }
    T **out() { *this = Com(); return &p; }
    explicit operator bool() const { return p; }
};

template <class I> struct Object : I {
    std::atomic<ULONG> count{1};
    virtual ~Object() = default;
    ULONG STDMETHODCALLTYPE AddRef() override { return ++count; }
    ULONG STDMETHODCALLTYPE Release() override { ULONG n = --count; if (!n) delete this; return n; }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void **out) override {
        bool ok = id == __uuidof(IUnknown) || id == __uuidof(I);
        *out = ok ? this : nullptr;
        if (ok) AddRef();
        return ok ? S_OK : E_NOINTERFACE;
    }
};

// Names on disk may hold half a surrogate pair, which crosses as three bytes and comes back whole.
static std::wstring wide(const uint8_t *p, size_t n) {
    std::wstring w;
    for (size_t i = 0; i < n;) {
        uint32_t c = p[i++];
        int more = c < 0x80 ? 0 : c < 0xE0 ? 1 : c < 0xF0 ? 2 : 3;
        if (more) c &= 0x3F >> more;
        while (more-- && i < n) c = c << 6 | (p[i++] & 0x3F);
        if (c >= 0x10000) { w += (wchar_t)(0xD7C0 + (c >> 10)); c = 0xDC00 | (c & 0x3FF); }
        w += (wchar_t)c;
    }
    return w;
}

static std::string narrow(const std::wstring &w) {
    std::string s;
    for (size_t i = 0; i < w.size(); i++) {
        uint32_t c = w[i];
        if (c >= 0xD800 && c < 0xDC00 && i + 1 < w.size() && w[i + 1] >= 0xDC00 && w[i + 1] < 0xE000) c = 0x10000 + ((c - 0xD800) << 10) + (w[++i] - 0xDC00u);
        if (c < 0x80) { s += (char)c; continue; }
        if (c < 0x800) s += (char)(0xC0 | c >> 6);
        else if (c < 0x10000) { s += (char)(0xE0 | c >> 12); s += (char)(0x80 | (c >> 6 & 0x3F)); }
        else { s += (char)(0xF0 | c >> 18); s += (char)(0x80 | (c >> 12 & 0x3F)); s += (char)(0x80 | (c >> 6 & 0x3F)); }
        s += (char)(0x80 | (c & 0x3F));
    }
    return s;
}

// A path in the form that has no length limit, and back.
// A path as Windows writes it, whichever way its slashes lean.
static std::wstring wide_path(const uint8_t *p, size_t n) {
    std::wstring w = wide(p, n);
    std::replace(w.begin(), w.end(), L'/', L'\\');
    return w;
}

static std::wstring long_path(const uint8_t *p, size_t n) {
    std::wstring w = wide_path(p, n);
    if (w.rfind(L"\\\\?\\", 0) == 0) return w;
    if (w.rfind(L"\\\\", 0) == 0) return L"\\\\?\\UNC\\" + w.substr(2);
    return L"\\\\?\\" + w;
}

static std::wstring short_path(std::wstring w) {
    if (w.rfind(L"\\\\?\\UNC\\", 0) == 0) return L"\\\\" + w.substr(8);
    if (w.rfind(L"\\\\?\\", 0) == 0) return w.substr(4);
    return w;
}

static std::wstring shown_path(const uint8_t *p, size_t n) { return short_path(wide_path(p, n)); }

static void post_event(Event e) {
    { std::lock_guard hold(g_lock); g_events.push_back(std::move(e)); }
    g_news = true;
    blood_win_wake_ui();
}

static void put(std::string &out, const std::string &field) { out += field; out += '\0'; }
static size_t answer(std::string text) { g_text = std::move(text); return g_text.size(); }

struct Handle {
    HANDLE h = INVALID_HANDLE_VALUE;
    explicit Handle(HANDLE h) : h(h) {}
    Handle(const Handle &) = delete;
    ~Handle() { if (*this) CloseHandle(h); }
    explicit operator bool() const { return h != INVALID_HANDLE_VALUE && h; }
};

static const DWORD SHARE = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;

static HANDLE open_at(const std::wstring &path, DWORD access, bool follow = false) {
    return CreateFileW(path.c_str(), access, SHARE, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | (follow ? 0 : FILE_FLAG_OPEN_REPARSE_POINT), nullptr);
}

static std::wstring path_of(HANDLE h) {
    std::wstring w(512, 0);
    DWORD n = GetFinalPathNameByHandleW(h, w.data(), (DWORD)w.size(), 0);
    if (n >= w.size()) { w.resize(n); n = GetFinalPathNameByHandleW(h, w.data(), (DWORD)w.size(), 0); }
    w.resize(n < w.size() ? n : 0);
    return short_path(w);
}

static Com<IShellItem> item_of(const std::wstring &path) {
    Com<IShellItem> item;
    SHCreateItemFromParsingName(path.c_str(), nullptr, IID_PPV_ARGS(item.out()));
    return item;
}

static Com<IDataObject> data_of(const std::wstring &path) {
    Com<IDataObject> data;
    if (auto item = item_of(path)) item->BindToHandler(nullptr, BHID_DataObject, IID_PPV_ARGS(data.out()));
    return data;
}

static void run(const wchar_t *what, const wchar_t *with = nullptr) { ShellExecuteW(g_window, nullptr, what, with, nullptr, SW_SHOWNORMAL); }

extern "C" {

// Windows wakes the window itself, so there is nothing to watch.
int64_t plat_open_pipe(uint64_t *writer) { *writer = 0; return -1; }
void plat_drain(void) {}

// Something is waiting: an event, or a step of a scan.
void plat_news(void) { g_news = true; blood_win_wake_ui(); }
bool plat_take_news(void) { return g_news.exchange(false); }

// The next waiting event's kind, or 0. Its text stays readable through plat_text.
int64_t plat_next(int64_t *nums, size_t n) {
    if (n < 5) return 0;
    std::lock_guard hold(g_lock);
    if (g_events.empty()) return 0;
    Event e = std::move(g_events.front());
    g_events.pop_front();
    g_text = std::move(e.text);
    nums[0] = (int64_t)g_text.size();
    nums[1] = e.a;
    nums[2] = e.b;
    nums[3] = (int64_t)(e.x * 1000);
    nums[4] = (int64_t)(e.y * 1000);
    return e.kind;
}

void plat_text(uint8_t *out, size_t cap) {
    size_t n = g_text.size() < cap ? g_text.size() : cap;
    if (n) memcpy(out, g_text.data(), n);
}

} // extern "C"

#pragma region Window

static double scale() { return g_window ? GetDpiForWindow(g_window) / 96.0 : 1.0; }

// Corners are square before Windows 11.
static bool square(void) {
    static const bool is = [] {
        OSVERSIONINFOW v = {};
        v.dwOSVersionInfoSize = sizeof v;
        auto ask = (LONG(WINAPI *)(OSVERSIONINFOW *))(void *)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlGetVersion");
        return ask && !ask(&v) && v.dwBuildNumber < 22000;
    }();
    return is;
}

static int64_t look(void) {
    DWORD light = 1, size = sizeof light;
    RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize", L"AppsUseLightTheme", RRF_RT_REG_DWORD, nullptr, &light, &size);
    BOOL moving = TRUE;
    SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &moving, 0);
    HIGHCONTRASTW contrast = {};
    contrast.cbSize = sizeof contrast;
    SystemParametersInfoW(SPI_GETHIGHCONTRAST, sizeof contrast, &contrast, 0);
    return (light ? 0 : 1) | (moving ? 0 : 2) | (contrast.dwFlags & HCF_HIGHCONTRASTON ? 4 : 0) | (square() ? 8 : 0);
}

// Windows 10's themes cut a window that draws its own title bar to the round shape of an older
// Windows, which also takes away its border and shadow.
static void keep_square(HWND w) {
    HRGN cut = CreateRectRgn(0, 0, 0, 0);
    if (GetWindowRgn(w, cut) != ERROR) SetWindowRgn(w, nullptr, TRUE);
    DeleteObject(cut);
}

static bool g_touchpad;

static LRESULT CALLBACK on_message(HWND w, UINT m, WPARAM a, LPARAM b) {
    switch (m) {
    case WM_MOUSEWHEEL:
    case WM_MOUSEHWHEEL: {
        INPUT_MESSAGE_SOURCE from = {};
        g_touchpad = GetCurrentInputMessageSource(&from) && from.deviceType == IMDT_TOUCHPAD;
        break;
    }
    case WM_RBUTTONDOWN:
        SetFocus(w);
        return 0;
    case WM_RBUTTONUP:
        post_event({EV_CONTEXT, 0, 0, GET_X_LPARAM(b) / scale(), GET_Y_LPARAM(b) / scale()});
        return 0;
    case WM_XBUTTONUP:
        post_event({EV_COMMAND, GET_XBUTTON_WPARAM(a) == XBUTTON1 ? GO_BACK : GO_FORWARD});
        return TRUE;
    case WM_DEVICECHANGE:
        if (a == DBT_DEVICEARRIVAL || a == DBT_DEVICEREMOVECOMPLETE) post_event({EV_MOUNTS});
        break;
    case WM_SETTINGCHANGE:
        post_event({EV_LOOK, look()});
        break;
    }
    LRESULT r = CallWindowProcW(g_toolkit, w, m, a, b);
    if (square() && (m == WM_WINDOWPOSCHANGED || m == WM_THEMECHANGED || m == WM_NCACTIVATE)) keep_square(w);
    return r;
}

// The toolkit lost the mouse to a menu or a drag; it still needs the button to come up.
static void let_go(void) {
    POINT at;
    GetCursorPos(&at);
    ScreenToClient(g_window, &at);
    PostMessageW(g_window, WM_LBUTTONUP, 0, MAKELPARAM(at.x, at.y));
}

static void save_place(void) {
    WINDOWPLACEMENT at = {};
    at.length = sizeof at;
    if (g_window && GetWindowPlacement(g_window, &at)) RegSetKeyValueW(HKEY_CURRENT_USER, KEY, L"Window", REG_BINARY, &at, sizeof at);
}

static void restore_place(void) {
    WINDOWPLACEMENT at = {};
    DWORD size = sizeof at;
    if (RegGetValueW(HKEY_CURRENT_USER, KEY, L"Window", RRF_RT_REG_BINARY, nullptr, &at, &size) || size != sizeof at) return;
    if (at.showCmd != SW_SHOWMAXIMIZED) at.showCmd = SW_SHOWNORMAL;
    // Not where a screen used to be.
    if (MonitorFromRect(&at.rcNormalPosition, MONITOR_DEFAULTTONULL)) SetWindowPlacement(g_window, &at);
}

extern "C" {

int64_t plat_look(void) { return look(); }

bool plat_touchpad(void) { return g_touchpad; }

// Takes over the window once the toolkit has opened it. The commands stay in a menu of the
// window's own, since Windows has no menu bar.
bool plat_adopt(const uint8_t *, size_t) {
    EnumThreadWindows(GetCurrentThreadId(), [](HWND w, LPARAM) -> BOOL {
        if (!IsWindowVisible(w) || GetWindow(w, GW_OWNER)) return TRUE;
        g_window = w;
        return FALSE;
    }, 0);
    if (!g_window) return false;
    OleInitialize(nullptr);
    g_toolkit = (WNDPROC)SetWindowLongPtrW(g_window, GWLP_WNDPROC, (LONG_PTR)on_message);
    if (square()) {
        DWORD on = DWMNCRP_ENABLED;
        DwmSetWindowAttribute(g_window, DWMWA_NCRENDERING_POLICY, &on, sizeof on);
        keep_square(g_window);
    }
    restore_place();
    // Menus follow the dark setting only for apps that ask, by a number uxtheme has no name for.
    if (HMODULE theme = LoadLibraryExW(L"uxtheme.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32)) {
        if (auto allow_dark = (int(WINAPI *)(int))(void *)GetProcAddress(theme, MAKEINTRESOURCEA(135))) allow_dark(1);
    }
    return true;
}

void plat_menu_state(uint64_t, uint64_t) {}
void plat_title(const uint8_t *p, size_t n) { SetWindowTextW(g_window, wide(p, n).c_str()); }

// The bar the window can be moved by, and the rectangles in it that take clicks.
void plat_titlebar(double height, const float *rects, size_t n) { if (g_window) blood_win_set_titlebar(g_window, (float)height, 0, rects, (uint32_t)(n / 4)); }

} // extern "C"

#pragma endregion
#pragma region Menus

// The apps that open a file, and the system's own way to choose another.
struct OpenWith {
    static const UINT FIRST = 0x7000, OTHER = 0x7FFF;
    std::wstring path;
    std::vector<Com<IAssocHandler>> apps;

    void fill(HMENU menu) {
        Com<IEnumAssocHandlers> all;
        const wchar_t *ext = PathFindExtensionW(path.c_str());
        if (*ext && SUCCEEDED(SHAssocEnumHandlers(ext, ASSOC_FILTER_RECOMMENDED, all.out()))) {
            Com<IAssocHandler> app;
            while (all->Next(1, app.out(), nullptr) == S_OK) {
                LPWSTR name = nullptr;
                if (FAILED(app->GetUIName(&name))) continue;
                AppendMenuW(menu, MF_STRING, FIRST + apps.size(), name);
                CoTaskMemFree(name);
                apps.push_back(app);
            }
        }
        if (!apps.empty()) AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(menu, MF_STRING, OTHER, L"Choose Another App\u2026");
    }

    void choose(UINT id) {
        if (id == OTHER) {
            OPENASINFO how = {path.c_str(), nullptr, OAIF_EXEC | OAIF_HIDE_REGISTRATION};
            SHOpenWithDialog(g_window, &how);
        } else if (auto data = data_of(path)) apps[id - FIRST]->Invoke(data.p);
    }
};

// One line per item: tag, state, title, shortcut. A title starting with ">" opens a submenu and
// "<" closes it; "-" is a separator.
static HMENU build_menu(const std::wstring &spec, OpenWith &apps) {
    HMENU root = CreatePopupMenu();
    std::vector<HMENU> stack = {root};
    bool line_due = false;
    for (size_t at = 0; at < spec.size();) {
        size_t end = spec.find(L'\n', at);
        std::vector<std::wstring> f(1);
        for (size_t i = at; i < end && i < spec.size(); i++) if (spec[i] == L'\t') f.emplace_back(); else f.back() += spec[i];
        at = end == std::wstring::npos ? spec.size() : end + 1;
        if (f.size() < 4) continue;
        std::wstring title;
        for (wchar_t c : f[2]) { title += c; if (c == L'&') title += c; }
        if (title == L"-") { line_due = GetMenuItemCount(stack.back()) > 0; continue; }
        if (title == L"<") { stack.pop_back(); line_due = false; continue; }
        if (line_due) AppendMenuW(stack.back(), MF_SEPARATOR, 0, nullptr);
        line_due = false;
        if (title[0] == L'>') {
            HMENU sub = CreatePopupMenu();
            AppendMenuW(stack.back(), MF_POPUP, (UINT_PTR)sub, title.c_str() + 1);
            if (title == L">Open With") apps.fill(sub);
            stack.push_back(sub);
            continue;
        }
        if (!f[3].empty()) title += L"\t" + f[3];
        UINT flags = MF_STRING | (f[1] == L"-" ? MF_GRAYED : 0) | (f[1] == L"x" ? MF_CHECKED : 0);
        AppendMenuW(stack.back(), flags, (UINT_PTR)_wtoi(f[0].c_str()), title.c_str());
    }
    return root;
}

// Shows a menu and waits for a choice. Answers its tag, or 0.
extern "C" int64_t plat_menu(const uint8_t *spec, size_t n, const uint8_t *path, size_t path_n, double x, double y) {
    if (!g_window) return 0;
    OpenWith apps{shown_path(path, path_n), {}};
    HMENU menu = build_menu(wide(spec, n), apps);
    POINT at = {(LONG)(x * scale()), (LONG)(y * scale())};
    ClientToScreen(g_window, &at);
    UINT id = (UINT)TrackPopupMenuEx(menu, TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON, at.x, at.y, g_window, nullptr);
    DestroyMenu(menu);
    let_go();
    if (id < OpenWith::FIRST) return id;
    apps.choose(id);
    return 0;
}

#pragma endregion
#pragma region Dragging to the Recycle Bin

// Covers the bottom bar while something is being dragged. It is a window of its own because the
// drag runs its own loop, during which the toolkit does not draw.
struct Bin final : Object<IDropTarget> {
    HWND window = nullptr;
    bool over = false, dropped = false;
    Com<IDropTargetHelper> image;
    Com<IDataObject> held;

    static LRESULT CALLBACK draw(HWND w, UINT m, WPARAM a, LPARAM b) {
        Bin *me = (Bin *)GetWindowLongPtrW(w, GWLP_USERDATA);
        if (m != WM_PAINT || !me) return DefWindowProcW(w, m, a, b);
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(w, &ps);
        RECT r;
        GetClientRect(w, &r);
        bool dark = look() & 1;
        HBRUSH back = CreateSolidBrush(me->over ? GetSysColor(COLOR_HIGHLIGHT) : dark ? RGB(0x34, 0x34, 0x37) : RGB(0xFF, 0xFF, 0xFF));
        FillRect(dc, &r, back);
        DeleteObject(back);
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, me->over ? GetSysColor(COLOR_HIGHLIGHTTEXT) : dark ? RGB(0xE9, 0xE9, 0xEB) : RGB(0x1D, 0x1D, 0x1F));
        NONCLIENTMETRICSW ncm = {};
        ncm.cbSize = sizeof ncm;
        SystemParametersInfoForDpi(SPI_GETNONCLIENTMETRICS, sizeof ncm, &ncm, 0, GetDpiForWindow(w));
        HFONT font = CreateFontIndirectW(&ncm.lfMessageFont);
        HGDIOBJ old = SelectObject(dc, font);
        DrawTextW(dc, L"Move to Recycle Bin", -1, &r, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        SelectObject(dc, old);
        DeleteObject(font);
        EndPaint(w, &ps);
        return 0;
    }

    Bin(RECT at) {
        static ATOM kind = [] {
            WNDCLASSW c = {};
            c.lpfnWndProc = draw;
            c.hInstance = GetModuleHandleW(nullptr);
            c.lpszClassName = L"PlateletBin";
            return RegisterClassW(&c);
        }();
        window = CreateWindowExW(WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, MAKEINTATOM(kind), L"", WS_POPUP, at.left, at.top, at.right - at.left, at.bottom - at.top, g_window, nullptr, GetModuleHandleW(nullptr), nullptr);
        SetWindowLongPtrW(window, GWLP_USERDATA, (LONG_PTR)this);
        DWORD round = 2; // DWMWCP_ROUND
        DwmSetWindowAttribute(window, 33 /* DWMWA_WINDOW_CORNER_PREFERENCE */, &round, sizeof round);
        CoCreateInstance(CLSID_DragDropHelper, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(image.out()));
        RegisterDragDrop(window, this);
        ShowWindow(window, SW_SHOWNOACTIVATE);
        UpdateWindow(window);
    }
    void close() { RevokeDragDrop(window); SetWindowLongPtrW(window, GWLP_USERDATA, 0); DestroyWindow(window); }

    // The words beside the pointer.
    void say(DROPIMAGETYPE type) {
        STGMEDIUM m = {};
        m.tymed = TYMED_HGLOBAL;
        m.hGlobal = GlobalAlloc(GHND, sizeof(DROPDESCRIPTION));
        auto *d = (DROPDESCRIPTION *)GlobalLock(m.hGlobal);
        d->type = type;
        if (type != DROPIMAGE_INVALID) { wcscpy_s(d->szMessage, L"Move to %1"); wcscpy_s(d->szInsert, L"Recycle Bin"); }
        GlobalUnlock(m.hGlobal);
        FORMATETC f = {(CLIPFORMAT)RegisterClipboardFormatW(CFSTR_DROPDESCRIPTION), nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
        if (FAILED(held->SetData(&f, &m, TRUE))) ReleaseStgMedium(&m);
    }
    void light(bool on) { over = on; InvalidateRect(window, nullptr, FALSE); UpdateWindow(window); }

    HRESULT STDMETHODCALLTYPE DragEnter(IDataObject *data, DWORD, POINTL p, DWORD *effect) override {
        data->AddRef();
        *held.out() = data;
        *effect = DROPEFFECT_COPY;
        say(DROPIMAGE_MOVE);
        if (image) image->DragEnter(window, data, (POINT *)&p, *effect);
        light(true);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE DragOver(DWORD, POINTL p, DWORD *effect) override {
        *effect = DROPEFFECT_COPY;
        if (image) image->DragOver((POINT *)&p, *effect);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE DragLeave() override {
        if (image) image->DragLeave();
        if (held) say(DROPIMAGE_INVALID);
        held = {};
        light(false);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Drop(IDataObject *data, DWORD, POINTL p, DWORD *effect) override {
        *effect = DROPEFFECT_COPY;
        if (image) image->Drop(data, (POINT *)&p, *effect);
        dropped = true;
        held = {};
        return S_OK;
    }
};

// Starts a real file drag, so any app can take the file. The place to drop it at x, y, w, h appears
// only when the file may go to the Recycle Bin.
extern "C" bool plat_drag(const uint8_t *path, size_t n, bool may_trash, double x, double y, double w, double h) {
    auto data = data_of(shown_path(path, n));
    if (!g_window || !data) return false;
    Bin *bin = nullptr;
    if (may_trash) {
        double k = scale(), edge = 8;
        POINT at = {(LONG)((x + edge) * k), (LONG)(y * k)};
        ClientToScreen(g_window, &at);
        bin = new Bin({at.x, at.y, at.x + (LONG)((w - 2 * edge) * k), at.y + (LONG)((h - edge) * k)});
    }
    // Never Move: a drop in File Explorer copies, so the only way out of a folder is the bin.
    DWORD effect = 0;
    SHDoDragDrop(g_window, data.p, nullptr, DROPEFFECT_COPY | DROPEFFECT_LINK, &effect);
    bool dropped = bin && bin->dropped;
    if (bin) { bin->close(); bin->Release(); }
    let_go();
    post_event({EV_DRAG_ENDED, dropped});
    return true;
}

#pragma endregion
#pragma region Files

// Asks on a thread of its own, so the window behind goes on drawing.
template <class F> static void aside(F f) {
    std::thread([f = std::move(f)] {
        CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        f();
        CoUninitialize();
    }).detach();
}

// Reads what stands at a path. Answers 0, or an error.
static DWORD identify(const std::wstring &path, int64_t *nums) {
    Handle f(open_at(path, FILE_READ_ATTRIBUTES));
    if (!f) return GetLastError();
    // A folder on the way that has become a link leads somewhere else than what was scanned.
    std::wstring real = path_of(f.h);
    if (!real.empty() && _wcsicmp(real.c_str(), short_path(path).c_str())) return ERROR_PATH_NOT_FOUND;
    BY_HANDLE_FILE_INFORMATION is;
    FILE_BASIC_INFO when;
    if (!GetFileInformationByHandle(f.h, &is) || !GetFileInformationByHandleEx(f.h, FileBasicInfo, &when, sizeof when)) return GetLastError();
    FILE_ATTRIBUTE_TAG_INFO tag = {};
    GetFileInformationByHandleEx(f.h, FileAttributeTagInfo, &tag, sizeof tag);
    DWORD a = is.dwFileAttributes;
    bool link = (a & FILE_ATTRIBUTE_REPARSE_POINT) && IsReparseTagNameSurrogate(tag.ReparseTag);
    bool folder = a & FILE_ATTRIBUTE_DIRECTORY;
    nums[0] = is.dwVolumeSerialNumber;
    nums[1] = (int64_t)((uint64_t)is.nFileIndexHigh << 32 | is.nFileIndexLow);
    nums[2] = link ? 0xA000 : folder ? 0x4000 : 0x8000;
    nums[3] = folder ? 0 : (int64_t)((uint64_t)is.nFileSizeHigh << 32 | is.nFileSizeLow);
    nums[4] = when.LastWriteTime.QuadPart / 10000000 - 11644473600;
    nums[5] = when.ChangeTime.QuadPart;
    nums[6] = 0;
    // A file another app holds open can't go now, but this account may remove it.
    Handle gone(open_at(path, DELETE));
    nums[7] = gone || GetLastError() == ERROR_SHARING_VIOLATION;
    nums[8] = (a & (FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS | FILE_ATTRIBUTE_RECALL_ON_OPEN)) != 0;
    return 0;
}

// Watches one item on its way to the Recycle Bin, and stops it if it would be deleted instead.
struct Recycling final : Object<IFileOperationProgressSink> {
    bool refused = false;
    HRESULT result = E_FAIL;
    std::wstring now;
    HRESULT STDMETHODCALLTYPE PreDeleteItem(DWORD flags, IShellItem *) override {
        if (flags & TSF_DELETE_RECYCLE_IF_POSSIBLE) return S_OK;
        refused = true;
        return E_ABORT;
    }
    HRESULT STDMETHODCALLTYPE PostDeleteItem(DWORD, IShellItem *, HRESULT hr, IShellItem *made) override {
        result = hr;
        LPWSTR p = nullptr;
        if (made && SUCCEEDED(made->GetDisplayName(SIGDN_FILESYSPATH, &p))) { now = p; CoTaskMemFree(p); }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE StartOperations() override { return S_OK; }
    HRESULT STDMETHODCALLTYPE FinishOperations(HRESULT) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE PreRenameItem(DWORD, IShellItem *, LPCWSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE PostRenameItem(DWORD, IShellItem *, LPCWSTR, HRESULT, IShellItem *) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE PreMoveItem(DWORD, IShellItem *, IShellItem *, LPCWSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE PostMoveItem(DWORD, IShellItem *, IShellItem *, LPCWSTR, HRESULT, IShellItem *) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE PreCopyItem(DWORD, IShellItem *, IShellItem *, LPCWSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE PostCopyItem(DWORD, IShellItem *, IShellItem *, LPCWSTR, HRESULT, IShellItem *) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE PreNewItem(DWORD, IShellItem *, LPCWSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE PostNewItem(DWORD, IShellItem *, LPCWSTR, LPCWSTR, DWORD, HRESULT, IShellItem *) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE UpdateProgress(UINT, UINT) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE ResetTimer() override { return S_OK; }
    HRESULT STDMETHODCALLTYPE PauseTimer() override { return S_OK; }
    HRESULT STDMETHODCALLTYPE ResumeTimer() override { return S_OK; }
};

extern "C" {

void plat_open(const uint8_t *path, size_t n) { run(shown_path(path, n).c_str()); }
void plat_open_link(const uint8_t *link, size_t n) { run(wide(link, n).c_str()); }
size_t plat_app_name(const uint8_t *, size_t) { return answer(""); }
void plat_open_app(const uint8_t *, size_t) {}
void plat_quick_look(const uint8_t *, size_t, bool, double, double, double, double) {}

void plat_reveal(const uint8_t *path, size_t n) {
    PIDLIST_ABSOLUTE id = nullptr;
    if (FAILED(SHParseDisplayName(shown_path(path, n).c_str(), nullptr, &id, 0, nullptr))) return;
    SHOpenFolderAndSelectItems(id, 0, nullptr, 0);
    CoTaskMemFree(id);
}

bool plat_info(const uint8_t *path, size_t n) { return SHObjectProperties(g_window, SHOP_FILEPATH, shown_path(path, n).c_str(), nullptr); }

void plat_copy(const uint8_t *path, size_t n, bool as_text) {
    std::wstring w = shown_path(path, n);
    if (!as_text) {
        if (auto data = data_of(w)) { OleSetClipboard(data.p); OleFlushClipboard(); }
        return;
    }
    HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE, (w.size() + 1) * sizeof(wchar_t));
    if (!g || !OpenClipboard(g_window)) return;
    memcpy(GlobalLock(g), w.c_str(), (w.size() + 1) * sizeof(wchar_t));
    GlobalUnlock(g);
    EmptyClipboard();
    SetClipboardData(CF_UNICODETEXT, g);
    CloseClipboard();
}

void plat_pick_folder(void) {
    aside([] {
        Com<IFileOpenDialog> panel;
        if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(panel.out())))) return;
        FILEOPENDIALOGOPTIONS how = 0;
        panel->GetOptions(&how);
        panel->SetOptions(how | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM);
        panel->SetOkButtonLabel(L"Scan");
        Com<IShellItem> picked;
        LPWSTR p = nullptr;
        if (FAILED(panel->Show(g_window)) || FAILED(panel->GetResult(picked.out())) || FAILED(picked->GetDisplayName(SIGDN_FILESYSPATH, &p))) return;
        post_event({EV_PICKED, 0, 0, 0, 0, narrow(p)});
        CoTaskMemFree(p);
    });
}

// Asks, and answers later. With an empty verb it only tells.
void plat_ask(const uint8_t *title, size_t tn, const uint8_t *text, size_t n, const uint8_t *verb, size_t vn, int64_t token) {
    aside([title = wide(title, tn), text = wide(text, n), verb = wide(verb, vn), token] {
        // Task dialogs live in the newer common controls, which shell32 has a manifest for.
        ACTCTXW want = {};
        want.cbSize = sizeof want;
        want.dwFlags = ACTCTX_FLAG_RESOURCE_NAME_VALID | ACTCTX_FLAG_ASSEMBLY_DIRECTORY_VALID;
        wchar_t dir[MAX_PATH];
        GetSystemDirectoryW(dir, MAX_PATH);
        want.lpSource = L"shell32.dll";
        want.lpAssemblyDirectory = dir;
        want.lpResourceName = MAKEINTRESOURCEW(124);
        HANDLE ctx = CreateActCtxW(&want);
        ULONG_PTR cookie = 0;
        if (ctx != INVALID_HANDLE_VALUE) ActivateActCtx(ctx, &cookie);
        TASKDIALOGCONFIG c = {};
        c.cbSize = sizeof c;
        c.hwndParent = g_window;
        c.dwFlags = TDF_ALLOW_DIALOG_CANCELLATION | TDF_POSITION_RELATIVE_TO_WINDOW | TDF_SIZE_TO_CONTENT;
        c.pszWindowTitle = L"Platelet";
        c.pszMainInstruction = title.c_str();
        c.pszContent = text.c_str();
        TASKDIALOG_BUTTON yes = {1000, verb.c_str()};
        if (!verb.empty()) { c.pButtons = &yes; c.cButtons = 1; c.dwCommonButtons = TDCBF_CANCEL_BUTTON; }
        int pressed = 0;
        auto show = (HRESULT(WINAPI *)(const TASKDIALOGCONFIG *, int *, int *, BOOL *))(void *)GetProcAddress(LoadLibraryW(L"comctl32.dll"), "TaskDialogIndirect");
        if (show) show(&c, &pressed, nullptr, nullptr);
        if (cookie) DeactivateActCtx(0, cookie);
        if (ctx != INVALID_HANDLE_VALUE) ReleaseActCtx(ctx);
        post_event({EV_ANSWER, token, pressed == 1000});
    });
}

int64_t plat_identity(const uint8_t *path, size_t n, int64_t *nums, size_t count) {
    return count < 9 ? ERROR_INVALID_PARAMETER : identify(long_path(path, n), nums);
}

// Moves one item to the Recycle Bin, if it is still exactly the item described by `want`. Answers 0
// with its new path as the text, -1 when something else stands there now, or 1 with the reason,
// which is empty when Windows has already explained it.
int64_t plat_trash(const uint8_t *path, size_t n, const int64_t *want, size_t count) {
    int64_t now[9];
    g_text.clear();
    if (count < 6 || identify(long_path(path, n), now) || memcmp(now, want, 6 * sizeof *now)) return -1;
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    auto item = item_of(shown_path(path, n));
    Com<IFileOperation> op;
    if (!item || FAILED(CoCreateInstance(CLSID_FileOperation, nullptr, CLSCTX_ALL, IID_PPV_ARGS(op.out())))) { answer("Windows can\u2019t move it. Its path may be too long."); return 1; }
    auto *sink = new Recycling;
    op->SetOperationFlags(FOFX_RECYCLEONDELETE | FOF_ALLOWUNDO | FOF_NOCONFIRMATION | FOF_WANTNUKEWARNING);
    op->SetOwnerWindow(g_window);
    op->DeleteItem(item.p, sink);
    HRESULT ran = op->PerformOperations();
    bool done = SUCCEEDED(ran) && SUCCEEDED(sink->result) && !sink->now.empty();
    if (done) answer(narrow(sink->now));
    else if (sink->refused) answer("This disk has no Recycle Bin, so it would be deleted for good.");
    sink->Release();
    return done ? 0 : 1;
}

// Puts a recycled item back, and never over something else. The bin's own note about it goes too.
bool plat_put_back(const uint8_t *from, size_t n, const uint8_t *to, size_t to_n) {
    std::wstring a = long_path(from, n), b = long_path(to, to_n);
    if (!MoveFileExW(a.c_str(), b.c_str(), 0)) return false;
    size_t name = a.rfind(L"\\$R");
    if (name != std::wstring::npos) { a[name + 2] = L'I'; DeleteFileW(a.c_str()); }
    return true;
}

size_t plat_canonical(const uint8_t *path, size_t n) {
    Handle f(open_at(long_path(path, n) + (n == 2 && path[1] == ':' ? L"\\" : L""), FILE_READ_ATTRIBUTES, true));
    if (!f) return 0;
    std::wstring w = path_of(f.h);
    return answer(w.empty() ? std::string((const char *)path, n) : narrow(w));
}

} // extern "C"

#pragma endregion
#pragma region Volumes

extern "C" {

// Each volume as name, path, device, total, free, free after purging, and "1" when built in.
size_t plat_volumes(void) {
    std::string out;
    wchar_t all[512] = {};
    GetLogicalDriveStringsW(511, all);
    // An empty card reader would otherwise ask for a card.
    DWORD before = 0;
    SetThreadErrorMode(SEM_FAILCRITICALERRORS, &before);
    for (wchar_t *d = all; *d; d += wcslen(d) + 1) {
        UINT type = GetDriveTypeW(d);
        ULARGE_INTEGER mine, total, free;
        wchar_t label[MAX_PATH + 1] = {};
        if ((type != DRIVE_FIXED && type != DRIVE_REMOVABLE) || !GetDiskFreeSpaceExW(d, &mine, &total, &free)) continue;
        GetVolumeInformationW(d, label, MAX_PATH, nullptr, nullptr, nullptr, nullptr, 0);
        std::string letter = narrow(std::wstring(d, 2));
        put(out, (*label ? narrow(label) : type == DRIVE_REMOVABLE ? "Removable Disk" : "Local Disk") + " (" + letter + ")");
        put(out, narrow(d));
        put(out, letter);
        put(out, std::to_string(total.QuadPart));
        put(out, std::to_string(free.QuadPart));
        put(out, std::to_string(free.QuadPart));
        put(out, type == DRIVE_FIXED ? "1" : "");
    }
    SetThreadErrorMode(before, nullptr);
    return answer(out);
}

// A disk mounted in a folder is a link, and scans never follow those.
size_t plat_foreign_mounts(void) { return answer(""); }
void plat_snapshots(const uint8_t *, size_t) {}

// Posts what a disk keeps besides files that can be seen: its Recycle Bin.
void plat_container(const uint8_t *device, size_t n) {
    aside([dev = wide(device, n)] {
        SHQUERYRBINFO bin = {};
        bin.cbSize = sizeof bin;
        std::string out;
        put(out, narrow(dev));
        put(out, "");
        put(out, "");
        if (SUCCEEDED(SHQueryRecycleBinW((dev + L"\\").c_str(), &bin))) {
            put(out, "Recycle Bin");
            put(out, narrow(dev));
            put(out, "Bin");
            put(out, std::to_string(bin.i64Size));
        }
        post_event({EV_CONTAINER, 1, 0, 0, 0, out});
    });
}

} // extern "C"

#pragma endregion
#pragma region Changes since last time

static bool ask_journal(HANDLE on, USN_JOURNAL_DATA_V0 &j) {
    DWORD got;
    return DeviceIoControl(on, FSCTL_QUERY_USN_JOURNAL, nullptr, 0, &j, sizeof j, &got, nullptr);
}

// Follows a folder on a thread, through the disk's journal, which also knows what happened while
// the app was closed. Disks without one are watched from now on.
struct Watcher {
    HANDLE stop = CreateEventW(nullptr, TRUE, FALSE, nullptr), folder = INVALID_HANDLE_VALUE;
    std::wstring root;
    int64_t token = 0;
    std::thread runs;
    static const size_t MANY = 20000;

    ~Watcher() {
        SetEvent(stop);
        if (runs.joinable()) runs.join();
        CloseHandle(stop);
        if (folder != INVALID_HANDLE_VALUE) CloseHandle(folder);
    }

    bool ours(const std::wstring &p) const {
        return p.size() >= root.size() && _wcsnicmp(p.c_str(), root.c_str(), root.size()) == 0 && (p.size() == root.size() || root.back() == L'\\' || p[root.size()] == L'\\');
    }

    void report(uint64_t event, const std::set<std::wstring> &paths, bool lost, bool caught_up) {
        std::string out;
        for (auto &p : paths) put(out, narrow(p));
        post_event({EV_CHANGED, (int64_t)event, (lost ? 1 : 0) | (caught_up ? 2 : 0) | token << 2, 0, 0, out});
    }

    // Every record names its folder by number.
    std::wstring folder_path(uint64_t id) {
        FILE_ID_DESCRIPTOR d = {};
        d.dwSize = sizeof d;
        d.Type = FileIdType;
        d.FileId.QuadPart = (LONGLONG)id;
        Handle f(OpenFileById(folder, &d, FILE_READ_ATTRIBUTES, SHARE, nullptr, FILE_FLAG_BACKUP_SEMANTICS));
        return f ? path_of(f.h) : L"";
    }

    void journal(USN_JOURNAL_DATA_V0 j, USN next) {
        std::vector<char> buf(1 << 18);
        bool first = true;
        for (;;) {
            std::set<uint64_t> folders;
            bool lost = false;
            for (;;) {
                READ_USN_JOURNAL_DATA_V0 ask = {};
                ask.StartUsn = next;
                ask.UsnJournalID = j.UsnJournalID;
                ask.ReasonMask = USN_REASON_DATA_EXTEND | USN_REASON_DATA_TRUNCATION | USN_REASON_FILE_CREATE | USN_REASON_FILE_DELETE | USN_REASON_RENAME_OLD_NAME
                    | USN_REASON_RENAME_NEW_NAME | USN_REASON_HARD_LINK_CHANGE | USN_REASON_COMPRESSION_CHANGE | USN_REASON_REPARSE_POINT_CHANGE | USN_REASON_CLOSE;
                DWORD got = 0;
                if (!DeviceIoControl(folder, FSCTL_READ_UNPRIVILEGED_USN_JOURNAL, &ask, sizeof ask, buf.data(), (DWORD)buf.size(), &got, nullptr)) { lost = true; break; }
                USN then = next;
                next = *(USN *)buf.data();
                for (DWORD at = sizeof(USN); at + sizeof(USN_RECORD_V2) <= got;) {
                    auto *r = (USN_RECORD_V2 *)(buf.data() + at);
                    if (r->MajorVersion == 2) folders.insert(r->ParentFileReferenceNumber);
                    at += r->RecordLength;
                }
                if (next == then || got <= sizeof(USN) || WaitForSingleObject(stop, 0) == WAIT_OBJECT_0) break;
            }
            if (WaitForSingleObject(stop, 0) == WAIT_OBJECT_0) return;
            std::set<std::wstring> paths;
            if (folders.size() > MANY) lost = true;
            else for (uint64_t id : folders) if (auto p = folder_path(id); !p.empty() && ours(p)) paths.insert(p);
            if (first || lost || !paths.empty()) report((uint64_t)next, paths, lost, first);
            first = false;
            if (lost) {
                if (!ask_journal(folder, j)) return;
                next = j.NextUsn;
            }
            if (WaitForSingleObject(stop, 2000) == WAIT_OBJECT_0) return;
        }
    }

    void live() {
        std::vector<DWORD> buf(1 << 14);
        OVERLAPPED o = {};
        o.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        report(0, {}, false, true);
        for (;;) {
            DWORD got = 0;
            if (!ReadDirectoryChangesW(folder, buf.data(), (DWORD)(buf.size() * 4), TRUE, FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME | FILE_NOTIFY_CHANGE_SIZE, nullptr, &o, nullptr)) break;
            HANDLE either[] = {stop, o.hEvent};
            if (WaitForMultipleObjects(2, either, FALSE, INFINITE) == WAIT_OBJECT_0) { CancelIo(folder); GetOverlappedResult(folder, &o, &got, TRUE); break; }
            if (!GetOverlappedResult(folder, &o, &got, FALSE)) break;
            std::set<std::wstring> paths;
            for (DWORD at = 0; got;) {
                auto *r = (FILE_NOTIFY_INFORMATION *)((char *)buf.data() + at);
                std::wstring name(r->FileName, r->FileNameLength / sizeof(wchar_t));
                size_t cut = name.rfind(L'\\');
                paths.insert(cut == std::wstring::npos ? root : root + (root.back() == L'\\' ? L"" : L"\\") + name.substr(0, cut));
                if (!r->NextEntryOffset) break;
                at += r->NextEntryOffset;
            }
            report(0, paths, !got, false);
            if (WaitForSingleObject(stop, 2000) == WAIT_OBJECT_0) break;
        }
        CloseHandle(o.hEvent);
    }
};

static Watcher *g_watcher;

// The volume's own folder answers for the journal without administrator rights.
static std::wstring volume_of(const std::wstring &path) {
    wchar_t top[MAX_PATH + 1];
    return GetVolumePathNameW(path.c_str(), top, MAX_PATH) ? top : L"";
}

extern "C" {

void plat_unwatch(void) { delete std::exchange(g_watcher, nullptr); }

// Reports folders that changed under `path` since event `since`, and from then on. `token` comes
// back with each report.
bool plat_watch(const uint8_t *path, size_t n, uint64_t since, int64_t token) {
    plat_unwatch();
    auto *w = new Watcher;
    std::wstring at = long_path(path, n);
    w->root = shown_path(path, n);
    w->token = token;
    w->folder = open_at(volume_of(at), FILE_READ_ATTRIBUTES | FILE_TRAVERSE | SYNCHRONIZE, true);
    USN_JOURNAL_DATA_V0 j;
    if (w->folder != INVALID_HANDLE_VALUE && ask_journal(w->folder, j)) {
        USN from = since ? (USN)since : j.NextUsn;
        if (from >= j.FirstUsn && from <= j.NextUsn) {
            w->runs = std::thread([w, j, from] { w->journal(j, from); });
            g_watcher = w;
            return true;
        }
    }
    if (w->folder != INVALID_HANDLE_VALUE) CloseHandle(w->folder);
    w->folder = CreateFileW(at.c_str(), FILE_LIST_DIRECTORY, SHARE, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED, nullptr);
    if (since || w->folder == INVALID_HANDLE_VALUE) { delete w; return false; }
    w->runs = std::thread([w] { w->live(); });
    g_watcher = w;
    return true;
}

// The journal's identity and its newest event. A different identity means saved event numbers
// mean nothing.
uint64_t plat_journal(const uint8_t *path, size_t n, uint64_t *hi, uint64_t *lo) {
    *hi = *lo = 0;
    std::wstring top = volume_of(long_path(path, n));
    Handle v(open_at(top, FILE_READ_ATTRIBUTES | FILE_TRAVERSE | SYNCHRONIZE, true));
    USN_JOURNAL_DATA_V0 j;
    DWORD serial = 0;
    if (!v || !ask_journal(v.h, j)) return 0;
    GetVolumeInformationW(top.c_str(), nullptr, 0, &serial, nullptr, nullptr, nullptr, 0);
    *hi = j.UsnJournalID;
    *lo = serial;
    return (uint64_t)j.NextUsn;
}

#pragma endregion
#pragma region Updates

static std::wstring own_path() {
    std::wstring me(32768, 0);
    me.resize(GetModuleFileNameW(nullptr, me.data(), (DWORD)me.size()));
    return me;
}

static bool fetch(const std::wstring &url, const std::wstring &to) { return SUCCEEDED(URLDownloadToFileW(nullptr, url.c_str(), to.c_str(), 0, nullptr)); }

static std::string contents(const std::wstring &path) {
    std::string all;
    Handle f(CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr));
    LARGE_INTEGER size;
    DWORD got = 0;
    if (!f || !GetFileSizeEx(f.h, &size) || size.QuadPart > 1 << 28) return all;
    all.resize((size_t)size.QuadPart);
    if (!ReadFile(f.h, all.data(), (DWORD)all.size(), &got, nullptr) || got != all.size()) all.clear();
    return all;
}

static std::string sha256(std::string &file) {
    uint8_t sum[32];
    std::string hex;
    if (BCryptHash(BCRYPT_SHA256_ALG_HANDLE, nullptr, 0, (PUCHAR)file.data(), (ULONG)file.size(), sum, sizeof sum)) return hex;
    for (uint8_t b : sum) for (int n : {b >> 4, b & 15}) hex += "0123456789abcdef"[n];
    return hex;
}

size_t plat_version(void) {
    std::wstring me = own_path();
    std::vector<char> info(GetFileVersionInfoSizeW(me.c_str(), nullptr));
    VS_FIXEDFILEINFO *v;
    UINT n;
    if (info.empty() || !GetFileVersionInfoW(me.c_str(), 0, (DWORD)info.size(), info.data()) || !VerQueryValueW(info.data(), L"\\", (void **)&v, &n)) return answer("");
    std::string s = std::to_string(HIWORD(v->dwProductVersionMS)) + "." + std::to_string(LOWORD(v->dwProductVersionMS));
    if (WORD patch = HIWORD(v->dwProductVersionLS)) s += "." + std::to_string(patch);
    return answer(s);
}

void plat_check_update(bool asked) {
    aside([asked] {
        // What an update left behind, once the version it replaced has had time to go.
        std::wstring old = own_path() + L".old";
        for (int i = 0; i < 20 && !DeleteFileW(old.c_str()) && GetLastError() != ERROR_FILE_NOT_FOUND; i++) Sleep(100);
        wchar_t dir[MAX_PATH], file[MAX_PATH];
        std::string found;
        if (GetTempPathW(MAX_PATH, dir) && GetTempFileNameW(dir, L"plt", 0, file)) {
            if (fetch(L"https://api.github.com/repos/LegendarySpy/Platelet/releases/latest", file)) found = contents(file);
            DeleteFileW(file);
        }
        post_event({EV_LATEST, asked, 0, 0, 0, found});
    });
}

// A running program cannot be overwritten, but it can be renamed.
void plat_install_update(const uint8_t *url, size_t n, const uint8_t *want, size_t wn) {
    aside([url = wide(url, n), want = std::string((const char *)want, wn)] {
        std::wstring me = own_path(), fresh = me + L".new", old = me + L".old";
        std::string file = fetch(url, fresh) ? contents(fresh) : "";
        bool done = !file.empty() && sha256(file) == want && MoveFileExW(me.c_str(), old.c_str(), MOVEFILE_REPLACE_EXISTING);
        if (done && !MoveFileExW(fresh.c_str(), me.c_str(), 0)) {
            MoveFileExW(old.c_str(), me.c_str(), 0);
            done = false;
        }
        DeleteFileW(fresh.c_str());
        post_event({EV_INSTALLED, done});
    });
}

void plat_relaunch(void) {
    save_place();
    ShellExecuteW(nullptr, L"open", own_path().c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

#pragma endregion
#pragma region Odds and ends

size_t plat_setting(const uint8_t *key, size_t n) {
    DWORD size = 0;
    std::wstring name = wide(key, n);
    if (RegGetValueW(HKEY_CURRENT_USER, KEY, name.c_str(), RRF_RT_REG_SZ, nullptr, nullptr, &size)) return answer("");
    std::wstring v(size / sizeof(wchar_t), 0);
    if (RegGetValueW(HKEY_CURRENT_USER, KEY, name.c_str(), RRF_RT_REG_SZ, nullptr, v.data(), &size)) return answer("");
    return answer(narrow(v.c_str()));
}

void plat_set_setting(const uint8_t *key, size_t n, const uint8_t *value, size_t vn) {
    std::wstring v = wide(value, vn);
    RegSetKeyValueW(HKEY_CURRENT_USER, KEY, wide(key, n).c_str(), REG_SZ, v.c_str(), (DWORD)((v.size() + 1) * sizeof(wchar_t)));
}

// The system's icon for a file or folder, as square RGBA. Answers how many pixels it has each way.
size_t plat_icon(const uint8_t *path, size_t n, bool folder, bool own, size_t px, uint8_t *out, size_t cap) {
    SHFILEINFOW is = {};
    // Icons for a kind of file come from its name alone, without a look at the disk.
    if (!SHGetFileInfoW(shown_path(path, n).c_str(), folder ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL, &is, sizeof is, SHGFI_SYSICONINDEX | (own ? 0 : SHGFI_USEFILEATTRIBUTES))) return 0;
    Com<IImageList> list;
    HICON icon = nullptr;
    int row = GetSystemMetrics(SM_CXSMICON), usual = GetSystemMetrics(SM_CXICON);
    int size = (int)px <= row ? SHIL_SMALL : (int)px <= usual ? SHIL_LARGE : SHIL_EXTRALARGE;
    if (FAILED(SHGetImageList(size, IID_PPV_ARGS(list.out()))) || FAILED(list->GetIcon(is.iIcon, ILD_TRANSPARENT, &icon))) return 0;
    ICONINFO parts = {};
    BITMAP b = {};
    size_t side = 0;
    if (GetIconInfo(icon, &parts) && parts.hbmColor && GetObjectW(parts.hbmColor, sizeof b, &b) && b.bmWidth == b.bmHeight && (size_t)b.bmWidth * b.bmWidth * 4 <= cap) {
        BITMAPINFO how = {};
        how.bmiHeader = {sizeof(BITMAPINFOHEADER), b.bmWidth, -b.bmWidth, 1, 32, BI_RGB, 0, 0, 0, 0, 0};
        HDC dc = GetDC(nullptr);
        if (GetDIBits(dc, parts.hbmColor, 0, b.bmWidth, out, &how, DIB_RGB_COLORS)) side = b.bmWidth;
        ReleaseDC(nullptr, dc);
        for (size_t i = 0; i < side * side; i++) std::swap(out[i * 4], out[i * 4 + 2]);
    }
    DeleteObject(parts.hbmColor);
    DeleteObject(parts.hbmMask);
    DestroyIcon(icon);
    return side;
}

// Opens the app again as administrator. Answers false when that was declined.
bool plat_elevate(void) {
    return (INT_PTR)ShellExecuteW(g_window, L"runas", own_path().c_str(), nullptr, nullptr, SW_SHOWNORMAL) > 32;
}

bool plat_elevated(void) { return IsUserAnAdmin(); }

// Leaves at once: a worker stuck on a dead network folder must not keep a closed app alive.
void plat_exit(void) {
    save_place();
    TerminateProcess(GetCurrentProcess(), 0);
}

} // extern "C"
#pragma endregion
