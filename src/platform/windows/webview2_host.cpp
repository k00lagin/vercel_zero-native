#include <windows.h>
#include <shellapi.h>

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <map>
#include <string>
#ifdef ZERO_NATIVE_USE_CEF
#include "include/cef_app.h"
#include "include/cef_browser.h"
#include "include/cef_client.h"
#include "include/cef_command_line.h"
#include "include/cef_life_span_handler.h"
#include "include/cef_load_handler.h"
#endif

#ifndef ZERO_NATIVE_CEF_DIR
#define ZERO_NATIVE_CEF_DIR "third_party/cef/windows"
#endif

namespace {

enum EventKind {
    kStart = 0,
    kFrame = 1,
    kShutdown = 2,
    kResize = 3,
    kWindowFrame = 4,
};

struct WindowsEvent {
    int kind;
    uint64_t window_id;
    double width;
    double height;
    double scale;
    double x;
    double y;
    int open;
    int focused;
    const char *label;
    size_t label_len;
    const char *title;
    size_t title_len;
};

using EventCallback = void (*)(void *, const WindowsEvent *);
using BridgeCallback = void (*)(void *, uint64_t, const char *, size_t, const char *, size_t);
#ifdef ZERO_NATIVE_USE_CEF
class WindowsCefClient;
#endif

struct Window {
    uint64_t id = 1;
    HWND hwnd = nullptr;
    std::string label;
    std::string title;
    double x = 0;
    double y = 0;
    double width = 720;
    double height = 480;
#ifdef ZERO_NATIVE_USE_CEF
    std::string fallback_url;
    CefRefPtr<CefBrowser> browser;
    CefRefPtr<CefClient> cef_client;
#endif
};

struct Host {
    HINSTANCE instance = GetModuleHandleW(nullptr);
    std::string app_name;
    std::string window_title;
    std::string bundle_id;
    std::string icon_path;
    EventCallback callback = nullptr;
    void *callback_context = nullptr;
    BridgeCallback bridge_callback = nullptr;
    void *bridge_context = nullptr;
    bool running = false;
    std::map<uint64_t, Window> windows;
};

static bool createNativeWindow(Host *host, Window &window);

static std::string slice(const char *bytes, size_t len) {
    return bytes && len > 0 ? std::string(bytes, len) : std::string();
}

static std::wstring widen(const std::string &value) {
    if (value.empty()) return std::wstring();
    int count = MultiByteToWideChar(CP_UTF8, 0, value.data(), (int)value.size(), nullptr, 0);
    std::wstring out((size_t)count, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, value.data(), (int)value.size(), out.data(), count);
    return out;
}

#ifdef ZERO_NATIVE_USE_CEF
static std::string narrow(const std::wstring &value) {
    if (value.empty()) return std::string();
    int count = WideCharToMultiByte(CP_UTF8, 0, value.data(), (int)value.size(), nullptr, 0, nullptr, nullptr);
    std::string out((size_t)count, '\0');
    WideCharToMultiByte(CP_UTF8, 0, value.data(), (int)value.size(), out.data(), count, nullptr, nullptr);
    return out;
}

static bool pathExists(const std::wstring &path) {
    return !path.empty() && GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES;
}

static std::wstring joinPath(const std::wstring &base, const std::wstring &child) {
    if (base.empty()) return child;
    if (child.empty()) return base;
    if (base.back() == L'\\' || base.back() == L'/') return base + child;
    return base + L"\\" + child;
}

static std::wstring executableDir() {
    wchar_t buffer[MAX_PATH] = {};
    DWORD len = GetModuleFileNameW(nullptr, buffer, MAX_PATH);
    std::wstring path(buffer, buffer + len);
    size_t slash = path.find_last_of(L"\\/");
    return slash == std::wstring::npos ? std::wstring() : path.substr(0, slash);
}

static std::wstring currentDir() {
    wchar_t buffer[MAX_PATH] = {};
    DWORD len = GetCurrentDirectoryW(MAX_PATH, buffer);
    return std::wstring(buffer, buffer + len);
}

static std::wstring absolutePath(const std::string &path) {
    std::wstring wide = widen(path);
    if (wide.empty()) return currentDir();
    if (wide.size() > 1 && wide[1] == L':') return wide;
    if (wide.size() > 1 && (wide[0] == L'\\' || wide[0] == L'/') && (wide[1] == L'\\' || wide[1] == L'/')) return wide;
    return joinPath(currentDir(), wide);
}

static std::string fileUrl(const std::wstring &path) {
    std::string value = narrow(path);
    for (char &ch : value) {
        if (ch == '\\') ch = '/';
    }
    if (value.size() >= 2 && value[1] == ':') return "file:///" + value;
    return "file://" + value;
}

static std::wstring resolvedAssetRoot(const std::string &root) {
    std::wstring root_path = absolutePath(root);
    if (pathExists(root_path)) return root_path;

    std::wstring package_path = joinPath(joinPath(executableDir(), L"..\\resources"), widen(root));
    if (pathExists(package_path)) return package_path;

    return root_path;
}

static std::string temporaryHtmlUrl(const std::string &html) {
    wchar_t temp_dir[MAX_PATH] = {};
    wchar_t temp_file[MAX_PATH] = {};
    if (!GetTempPathW(MAX_PATH, temp_dir) || !GetTempFileNameW(temp_dir, L"znc", 0, temp_file)) {
        return "about:blank";
    }
    HANDLE file = CreateFileW(temp_file, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return "about:blank";
    DWORD written = 0;
    WriteFile(file, html.data(), (DWORD)html.size(), &written, nullptr);
    CloseHandle(file);
    return fileUrl(temp_file);
}

static std::wstring cefResourcesDir() {
    std::wstring packaged = joinPath(executableDir(), L"..\\resources\\cef");
    if (pathExists(packaged)) return packaged;
    return joinPath(absolutePath(ZERO_NATIVE_CEF_DIR), L"Resources");
}

static std::wstring cefCacheDir() {
    wchar_t local_app_data[MAX_PATH] = {};
    DWORD len = GetEnvironmentVariableW(L"LOCALAPPDATA", local_app_data, MAX_PATH);
    std::wstring root = len > 0 ? std::wstring(local_app_data, local_app_data + len) : currentDir();
    std::wstring dir = joinPath(root, L"zero-native\\cef-cache");
    CreateDirectoryW(joinPath(root, L"zero-native").c_str(), nullptr);
    CreateDirectoryW(dir.c_str(), nullptr);
    return dir;
}

static bool g_cef_initialized = false;
static bool g_cef_subprocess_checked = false;

static void executeCefSubprocessIfNeeded(HINSTANCE instance) {
    if (g_cef_subprocess_checked) return;
    g_cef_subprocess_checked = true;

    CefMainArgs args(instance);
    int exit_code = CefExecuteProcess(args, nullptr, nullptr);
    if (exit_code >= 0) ExitProcess((UINT)exit_code);
}

static bool ensureCefInitialized(HINSTANCE instance) {
    if (g_cef_initialized) return true;
    executeCefSubprocessIfNeeded(instance);

    CefMainArgs args(instance);

    CefSettings settings;
    settings.no_sandbox = true;
    settings.multi_threaded_message_loop = true;
    settings.log_severity = LOGSEVERITY_WARNING;
    CefString(&settings.resources_dir_path).FromString(narrow(cefResourcesDir()));
    CefString(&settings.locales_dir_path).FromString(narrow(joinPath(cefResourcesDir(), L"locales")));
    CefString(&settings.root_cache_path).FromString(narrow(cefCacheDir()));
    CefString(&settings.cache_path).FromString(narrow(joinPath(cefCacheDir(), L"Default")));

    if (!CefInitialize(args, settings, nullptr, nullptr)) {
        return false;
    }
    g_cef_initialized = true;
    return true;
}

static void resizeBrowser(Window &window) {
    if (!window.browser) return;
    HWND browser_hwnd = window.browser->GetHost()->GetWindowHandle();
    RECT rect = {};
    if (window.hwnd && GetClientRect(window.hwnd, &rect)) {
        MoveWindow(browser_hwnd, 0, 0, rect.right - rect.left, rect.bottom - rect.top, TRUE);
    }
    window.browser->GetHost()->WasResized();
}

class WindowsCefClient final : public CefClient, public CefLifeSpanHandler, public CefLoadHandler {
public:
    WindowsCefClient(Host *host, uint64_t window_id) : host_(host), window_id_(window_id) {}

    CefRefPtr<CefLifeSpanHandler> GetLifeSpanHandler() override {
        return this;
    }

    CefRefPtr<CefLoadHandler> GetLoadHandler() override {
        return this;
    }

    void OnAfterCreated(CefRefPtr<CefBrowser> browser) override {
        auto found = host_ ? host_->windows.find(window_id_) : std::map<uint64_t, Window>::iterator();
        if (!host_ || found == host_->windows.end()) return;
        found->second.browser = browser;
        resizeBrowser(found->second);
    }

    void OnBeforeClose(CefRefPtr<CefBrowser> browser) override {
        (void)browser;
        if (!host_) return;
        auto found = host_->windows.find(window_id_);
        if (found != host_->windows.end()) found->second.browser = nullptr;
    }

    void OnLoadError(CefRefPtr<CefBrowser> browser, CefRefPtr<CefFrame> frame, ErrorCode errorCode, const CefString& errorText, const CefString& failedUrl) override {
        (void)browser;
        (void)errorText;
        if (!frame || !frame->IsMain() || errorCode != ERR_FILE_NOT_FOUND || !host_) return;
        auto found = host_->windows.find(window_id_);
        if (found == host_->windows.end() || found->second.fallback_url.empty()) return;
        if (failedUrl.ToString() == found->second.fallback_url) return;
        frame->LoadURL(found->second.fallback_url);
    }

private:
    Host *host_;
    uint64_t window_id_;
    IMPLEMENT_REFCOUNTING(WindowsCefClient);
};

static std::string resolveUrl(const char *source, size_t source_len, int source_kind, const char *asset_root, size_t asset_root_len, const char *asset_entry, size_t asset_entry_len) {
    std::string source_text = slice(source, source_len);
    if (source_kind == 0) return temporaryHtmlUrl(source_text);
    if (source_kind == 1) return source_text;

    std::string root = slice(asset_root, asset_root_len);
    std::string entry = slice(asset_entry, asset_entry_len);
    if (entry.empty()) entry = "index.html";
    while (!entry.empty() && (entry[0] == '/' || entry[0] == '\\')) entry.erase(entry.begin());
    return fileUrl(joinPath(resolvedAssetRoot(root), widen(entry)));
}

static void loadCefWindow(Host *host, Window &window, const char *source, size_t source_len, int source_kind, const char *asset_root, size_t asset_root_len, const char *asset_entry, size_t asset_entry_len, int spa_fallback) {
    if (!ensureCefInitialized(host->instance)) return;
    std::string url = resolveUrl(source, source_len, source_kind, asset_root, asset_root_len, asset_entry, asset_entry_len);
    window.fallback_url = (source_kind == 2 && spa_fallback) ? url : std::string();
    if (window.browser) {
        window.browser->GetMainFrame()->LoadURL(url);
        return;
    }
    if (!window.hwnd) createNativeWindow(host, window);
    if (!window.hwnd) return;

    RECT rect = {};
    GetClientRect(window.hwnd, &rect);
    CefWindowInfo window_info;
    window_info.SetAsChild(window.hwnd, CefRect(0, 0, rect.right - rect.left, rect.bottom - rect.top));
    CefBrowserSettings browser_settings;
    CefRefPtr<WindowsCefClient> client = new WindowsCefClient(host, window.id);
    window.cef_client = client;
    CefBrowserHost::CreateBrowser(window_info, client.get(), url, browser_settings, nullptr, nullptr);
}
#endif

static size_t boundedLen(const char *text, size_t limit) {
    size_t len = 0;
    while (len < limit && text[len] != '\0') ++len;
    return len;
}

static void emit(Host *host, const Window &window, EventKind kind) {
    if (!host || !host->callback) return;
    RECT rect = {};
    if (window.hwnd) GetClientRect(window.hwnd, &rect);
    WindowsEvent event = {};
    event.kind = kind;
    event.window_id = window.id;
    event.width = rect.right > rect.left ? (double)(rect.right - rect.left) : window.width;
    event.height = rect.bottom > rect.top ? (double)(rect.bottom - rect.top) : window.height;
    event.scale = 1.0;
    event.x = window.x;
    event.y = window.y;
    event.open = window.hwnd != nullptr;
    event.focused = window.hwnd && GetFocus() == window.hwnd;
    event.label = window.label.c_str();
    event.label_len = window.label.size();
    event.title = window.title.c_str();
    event.title_len = window.title.size();
    host->callback(host->callback_context, &event);
}

static Host *hostFromWindow(HWND hwnd) {
    return reinterpret_cast<Host *>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
}

static LRESULT CALLBACK windowProc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam) {
    if (message == WM_NCCREATE) {
        auto *create = reinterpret_cast<CREATESTRUCTW *>(lparam);
        auto *host = reinterpret_cast<Host *>(create->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(host));
    }
    Host *host = hostFromWindow(hwnd);
    switch (message) {
        case WM_SIZE:
            if (host) {
                for (auto &entry : host->windows) {
                    if (entry.second.hwnd == hwnd) {
#ifdef ZERO_NATIVE_USE_CEF
                        resizeBrowser(entry.second);
#endif
                        emit(host, entry.second, kResize);
                    }
                }
            }
            return 0;
        case WM_SETFOCUS:
        case WM_KILLFOCUS:
        case WM_MOVE:
            if (host) {
                for (auto &entry : host->windows) {
                    if (entry.second.hwnd == hwnd) emit(host, entry.second, kWindowFrame);
                }
            }
            return 0;
        case WM_TIMER:
            if (host) {
                for (auto &entry : host->windows) emit(host, entry.second, kFrame);
            }
            return 0;
        case WM_CLOSE:
            DestroyWindow(hwnd);
            return 0;
        case WM_DESTROY:
            if (host) {
                for (auto &entry : host->windows) {
                    if (entry.second.hwnd == hwnd) {
                        entry.second.hwnd = nullptr;
                        emit(host, entry.second, kWindowFrame);
                    }
                }
                bool any_open = false;
                for (auto &entry : host->windows) any_open = any_open || entry.second.hwnd;
                if (!any_open) PostQuitMessage(0);
            }
            return 0;
    }
    return DefWindowProcW(hwnd, message, wparam, lparam);
}

static ATOM registerClass(Host *host) {
    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = windowProc;
    wc.hInstance = host->instance;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
    wc.lpszClassName = L"ZeroNativeWindowsHost";
    return RegisterClassExW(&wc);
}

static bool createNativeWindow(Host *host, Window &window) {
    registerClass(host);
    std::wstring title = widen(window.title.empty() ? host->window_title : window.title);
    HWND hwnd = CreateWindowExW(
        0,
        L"ZeroNativeWindowsHost",
        title.c_str(),
        WS_OVERLAPPEDWINDOW,
        CW_USEDEFAULT,
        CW_USEDEFAULT,
        (int)window.width,
        (int)window.height,
        nullptr,
        nullptr,
        host->instance,
        host);
    if (!hwnd) return false;
    window.hwnd = hwnd;
    ShowWindow(hwnd, SW_SHOW);
    UpdateWindow(hwnd);
    SetTimer(hwnd, 1, 16, nullptr);
    return true;
}

} // namespace

extern "C" {

void zero_native_windows_load_window_webview(Host *host, uint64_t window_id, const char *source, size_t source_len, int source_kind, const char *asset_root, size_t asset_root_len, const char *asset_entry, size_t asset_entry_len, const char *asset_origin, size_t asset_origin_len, int spa_fallback);
void zero_native_windows_bridge_respond_window(Host *host, uint64_t window_id, const char *response, size_t response_len);

Host *zero_native_windows_create(const char *app_name, size_t app_name_len, const char *window_title, size_t window_title_len, const char *bundle_id, size_t bundle_id_len, const char *icon_path, size_t icon_path_len, const char *window_label, size_t window_label_len, double x, double y, double width, double height, int restore_frame) {
    (void)restore_frame;
#ifdef ZERO_NATIVE_USE_CEF
    executeCefSubprocessIfNeeded(GetModuleHandleW(nullptr));
#endif
    Host *host = new Host();
    host->app_name = slice(app_name, app_name_len);
    host->window_title = slice(window_title, window_title_len);
    host->bundle_id = slice(bundle_id, bundle_id_len);
    host->icon_path = slice(icon_path, icon_path_len);
    Window window;
    window.id = 1;
    window.label = slice(window_label, window_label_len);
    window.title = host->window_title.empty() ? host->app_name : host->window_title;
    window.x = x;
    window.y = y;
    window.width = width;
    window.height = height;
    host->windows[window.id] = window;
    return host;
}

void zero_native_windows_destroy(Host *host) {
    if (!host) return;
#ifdef ZERO_NATIVE_USE_CEF
    if (g_cef_initialized) {
        for (auto &entry : host->windows) {
            if (entry.second.browser) entry.second.browser->GetHost()->CloseBrowser(true);
        }
    }
#endif
    delete host;
}

void zero_native_windows_run(Host *host, EventCallback callback, void *context) {
    if (!host) return;
    host->callback = callback;
    host->callback_context = context;
    host->running = true;
    if (!host->windows.empty()) createNativeWindow(host, host->windows.begin()->second);
    WindowsEvent start = {};
    start.kind = kStart;
    start.window_id = 1;
    callback(context, &start);
    for (auto &entry : host->windows) {
        emit(host, entry.second, kResize);
        emit(host, entry.second, kWindowFrame);
    }
    MSG message = {};
    while (host->running && GetMessageW(&message, nullptr, 0, 0) > 0) {
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
    WindowsEvent shutdown = {};
    shutdown.kind = kShutdown;
    shutdown.window_id = 1;
    callback(context, &shutdown);
}

void zero_native_windows_stop(Host *host) {
    if (!host) return;
    host->running = false;
    PostQuitMessage(0);
}

void zero_native_windows_load_webview(Host *host, const char *source, size_t source_len, int source_kind, const char *asset_root, size_t asset_root_len, const char *asset_entry, size_t asset_entry_len, const char *asset_origin, size_t asset_origin_len, int spa_fallback) {
    zero_native_windows_load_window_webview(host, 1, source, source_len, source_kind, asset_root, asset_root_len, asset_entry, asset_entry_len, asset_origin, asset_origin_len, spa_fallback);
}

void zero_native_windows_load_window_webview(Host *host, uint64_t window_id, const char *source, size_t source_len, int source_kind, const char *asset_root, size_t asset_root_len, const char *asset_entry, size_t asset_entry_len, const char *asset_origin, size_t asset_origin_len, int spa_fallback) {
    (void)asset_origin;
    (void)asset_origin_len;
    if (!host) return;
    auto found = host->windows.find(window_id);
    if (found == host->windows.end()) return;
#ifdef ZERO_NATIVE_USE_CEF
    loadCefWindow(host, found->second, source, source_len, source_kind, asset_root, asset_root_len, asset_entry, asset_entry_len, spa_fallback);
#else
    (void)source;
    (void)source_len;
    (void)source_kind;
    (void)asset_root;
    (void)asset_root_len;
    (void)asset_entry;
    (void)asset_entry_len;
    (void)spa_fallback;
#endif
    emit(host, found->second, kWindowFrame);
}

void zero_native_windows_set_bridge_callback(Host *host, BridgeCallback callback, void *context) {
    if (!host) return;
    host->bridge_callback = callback;
    host->bridge_context = context;
}

void zero_native_windows_bridge_respond(Host *host, const char *response, size_t response_len) {
    zero_native_windows_bridge_respond_window(host, 1, response, response_len);
}

void zero_native_windows_bridge_respond_window(Host *host, uint64_t window_id, const char *response, size_t response_len) {
    (void)host;
    (void)window_id;
    (void)response;
    (void)response_len;
}

void zero_native_windows_emit_window_event(Host *host, uint64_t window_id, const char *name, size_t name_len, const char *detail_json, size_t detail_json_len) {
    (void)host;
    (void)window_id;
    (void)name;
    (void)name_len;
    (void)detail_json;
    (void)detail_json_len;
}

void zero_native_windows_set_security_policy(Host *host, const char *allowed_origins, size_t allowed_origins_len, const char *external_urls, size_t external_urls_len, int external_action) {
    (void)host;
    (void)allowed_origins;
    (void)allowed_origins_len;
    (void)external_urls;
    (void)external_urls_len;
    (void)external_action;
}

int zero_native_windows_create_window(Host *host, uint64_t window_id, const char *window_title, size_t window_title_len, const char *window_label, size_t window_label_len, double x, double y, double width, double height, int restore_frame) {
    (void)restore_frame;
    if (!host || host->windows.find(window_id) != host->windows.end()) return 0;
    Window window;
    window.id = window_id;
    window.title = slice(window_title, window_title_len);
    window.label = slice(window_label, window_label_len);
    window.x = x;
    window.y = y;
    window.width = width;
    window.height = height;
    bool ok = createNativeWindow(host, window);
    host->windows[window_id] = window;
    return ok ? 1 : 0;
}

int zero_native_windows_focus_window(Host *host, uint64_t window_id) {
    if (!host) return 0;
    auto found = host->windows.find(window_id);
    if (found == host->windows.end() || !found->second.hwnd) return 0;
    SetForegroundWindow(found->second.hwnd);
    SetFocus(found->second.hwnd);
    return 1;
}

int zero_native_windows_close_window(Host *host, uint64_t window_id) {
    if (!host) return 0;
    auto found = host->windows.find(window_id);
    if (found == host->windows.end() || !found->second.hwnd) return 0;
    DestroyWindow(found->second.hwnd);
    return 1;
}

size_t zero_native_windows_clipboard_read(Host *host, char *buffer, size_t buffer_len) {
    (void)host;
    if (!buffer || buffer_len == 0 || !OpenClipboard(nullptr)) return 0;
    HANDLE handle = GetClipboardData(CF_TEXT);
    if (!handle) {
        CloseClipboard();
        return 0;
    }
    const char *text = static_cast<const char *>(GlobalLock(handle));
    if (!text) {
        CloseClipboard();
        return 0;
    }
    size_t len = boundedLen(text, buffer_len);
    memcpy(buffer, text, len);
    GlobalUnlock(handle);
    CloseClipboard();
    return len;
}

void zero_native_windows_clipboard_write(Host *host, const char *text, size_t text_len) {
    (void)host;
    if (!OpenClipboard(nullptr)) return;
    EmptyClipboard();
    HGLOBAL handle = GlobalAlloc(GMEM_MOVEABLE, text_len + 1);
    if (handle) {
        char *dest = static_cast<char *>(GlobalLock(handle));
        memcpy(dest, text, text_len);
        dest[text_len] = '\0';
        GlobalUnlock(handle);
        SetClipboardData(CF_TEXT, handle);
    }
    CloseClipboard();
}

}
