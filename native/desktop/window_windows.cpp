#include "window.h"

#include "session.h"

#define UNICODE
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <wrl.h>

#include <WebView2.h>
#include <WebView2EnvironmentOptions.h>

#include <algorithm>
#include <stdexcept>

namespace fast_chunk {
namespace {

using Microsoft::WRL::Callback;
using Microsoft::WRL::ComPtr;
using Microsoft::WRL::Make;
using Json = nlohmann::ordered_json;

constexpr UINT runTask = WM_APP + 1;
constexpr int iconResource = 1;
constexpr const wchar_t* runtimeDownload = L"https://go.microsoft.com/fwlink/p/?LinkId=2124703";

std::wstring wide(std::string_view text) {
    if (text.empty()) return {};
    std::wstring output(static_cast<std::size_t>(MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0)), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), output.data(), static_cast<int>(output.size()));
    return output;
}

std::string narrow(std::wstring_view text) {
    if (text.empty()) return {};
    std::string output(static_cast<std::size_t>(WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr)), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), output.data(), static_cast<int>(output.size()), nullptr, nullptr);
    return output;
}

// Text returned by COM functions, which the caller has to free.
class ComText {
public:
    ComText() = default;
    ComText(const ComText&) = delete;
    ComText& operator=(const ComText&) = delete;
    ~ComText() { CoTaskMemFree(text_); }
    LPWSTR* operator&() { return &text_; }
    std::wstring_view view() const { return text_ ? std::wstring_view(text_) : std::wstring_view(); }

private:
    LPWSTR text_ = nullptr;
};

void check(HRESULT result, const char* action) {
    if (FAILED(result)) throw std::runtime_error(std::string(action) + " failed with code " + std::to_string(static_cast<unsigned long>(result)));
}

void openLink(std::wstring_view url) {
    if (url.starts_with(L"https://")) ShellExecuteW(nullptr, L"open", std::wstring(url).c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

class WindowsWindow final : public Window {
public:
    explicit WindowsWindow(WindowEvents events) : events_(std::move(events)) {
        check(OleInitialize(nullptr), "Starting the window system");
        WNDCLASSEXW kind{};
        kind.cbSize = sizeof(kind);
        kind.lpfnWndProc = handle;
        kind.hInstance = GetModuleHandleW(nullptr);
        kind.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        kind.hIcon = LoadIconW(kind.hInstance, MAKEINTRESOURCEW(iconResource));
        kind.hbrBackground = static_cast<HBRUSH>(GetStockObject(WHITE_BRUSH));
        kind.lpszClassName = L"FastChunkWindow";
        RegisterClassExW(&kind);

        const auto scale = [](int size) { return MulDiv(size, static_cast<int>(GetDpiForSystem()), USER_DEFAULT_SCREEN_DPI); };
        RECT screen{};
        SystemParametersInfoW(SPI_GETWORKAREA, 0, &screen, 0);
        const auto width = std::min(scale(1280), static_cast<int>(screen.right - screen.left));
        const auto height = std::min(scale(800), static_cast<int>(screen.bottom - screen.top));
        window_ = CreateWindowExW(0, kind.lpszClassName, L"Chunker...", WS_OVERLAPPEDWINDOW,
                                  screen.left + (screen.right - screen.left - width) / 2, screen.top + (screen.bottom - screen.top - height) / 2,
                                  width, height, nullptr, nullptr, kind.hInstance, this);
        if (!window_) throw std::runtime_error("Cannot open a window");
    }

    ~WindowsWindow() override {
        if (controller_) controller_->Close();
        view_.Reset();
        controller_.Reset();
        environment_.Reset();
        OleUninitialize();
    }

    void run() override {
        startView();
        ShowWindow(window_, SW_SHOWDEFAULT);
        for (MSG message; GetMessageW(&message, nullptr, 0, 0) > 0;) {
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
        events_.closed();
        if (!failure_.empty()) throw std::runtime_error(failure_);
    }

    void send(std::string json) override {
        post([this, json = std::move(json)] {
            if (view_) view_->ExecuteScript(wide("window.fastChunkReceive?.(" + json + ")").c_str(), nullptr);
        });
    }

    void chooseSaveFile(std::string name, std::function<void(std::optional<std::filesystem::path>)> chosen) override {
        post([this, name = std::move(name), chosen = std::move(chosen)] { chosen(saveDialog(wide(name))); });
    }

private:
    void post(std::function<void()> task) {
        auto* copy = new std::function<void()>(std::move(task));
        if (!PostMessageW(window_, runTask, 0, reinterpret_cast<LPARAM>(copy))) delete copy;
    }

    void fail(std::string reason) {
        failure_ = std::move(reason);
        PostQuitMessage(1);
    }

    std::optional<std::filesystem::path> saveDialog(const std::wstring& name) {
        ComPtr<IFileSaveDialog> dialog;
        ComPtr<IShellItem> item;
        ComText path;
        if (FAILED(CoCreateInstance(CLSID_FileSaveDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dialog)))) return std::nullopt;
        dialog->SetFileName(name.c_str());
        const auto* extension = PathFindExtensionW(name.c_str());
        if (*extension == L'.') {
            const auto pattern = L"*" + std::wstring(extension);
            const COMDLG_FILTERSPEC filters[]{{pattern.c_str(), pattern.c_str()}, {L"*.*", L"*.*"}};
            dialog->SetFileTypes(2, filters);
            dialog->SetDefaultExtension(extension + 1);
        }
        if (FAILED(dialog->Show(window_)) || FAILED(dialog->GetResult(&item)) ||
            FAILED(item->GetDisplayName(SIGDN_FILESYSPATH, &path))) return std::nullopt;
        return std::filesystem::path(path.view());
    }

    void startView() {
        PWSTR folder = nullptr;
        std::filesystem::path data;
        if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &folder))) data = std::filesystem::path(folder) / L"Fast-chunk" / L"WebView2";
        CoTaskMemFree(folder);

        const auto options = Make<CoreWebView2EnvironmentOptions>();
        ComPtr<ICoreWebView2EnvironmentOptions4> schemes;
        check(options.As(&schemes), "Preparing the web view");
        std::vector<ComPtr<CoreWebView2CustomSchemeRegistration>> registrations;
        std::vector<ICoreWebView2CustomSchemeRegistration*> pointers;
        const wchar_t* origin = L"app://ui";
        for (const auto* name : {L"app", L"static", L"session"}) {
            auto scheme = Make<CoreWebView2CustomSchemeRegistration>(name);
            scheme->put_TreatAsSecure(TRUE);
            scheme->put_HasAuthorityComponent(TRUE);
            scheme->SetAllowedOrigins(1, &origin);
            pointers.push_back(scheme.Get());
            registrations.push_back(std::move(scheme));
        }
        schemes->SetCustomSchemeRegistrations(static_cast<UINT32>(pointers.size()), pointers.data());

        const auto result = CreateCoreWebView2EnvironmentWithOptions(nullptr, data.c_str(), options.Get(),
            Callback<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler>([this](HRESULT status, ICoreWebView2Environment* environment) {
                if (FAILED(status) || !environment) {
                    fail("The web view of Windows could not start (" + std::to_string(static_cast<unsigned long>(status)) + ").");
                    return S_OK;
                }
                environment_ = environment;
                createController();
                return S_OK;
            }).Get());
        if (result == HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND)) {
            // Windows 11 always includes the web view, but some installations of Windows 10 lack it.
            if (MessageBoxW(window_, L"Fast-chunk needs the Microsoft Edge WebView2 Runtime, which is missing on this computer. "
                                     L"Download it from Microsoft now?", L"Fast-chunk", MB_YESNO | MB_ICONINFORMATION) == IDYES) openLink(runtimeDownload);
            PostQuitMessage(1);
        } else {
            check(result, "Starting the web view");
        }
    }

    void createController() {
        const auto created = Callback<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler>(
            [this](HRESULT status, ICoreWebView2Controller* controller) {
                if (FAILED(status) || !controller) {
                    fail("The web view of Windows could not open (" + std::to_string(static_cast<unsigned long>(status)) + ").");
                    return S_OK;
                }
                controller_ = controller;
                controller_->get_CoreWebView2(&view_);
                prepareView();
                return S_OK;
            });
        ComPtr<ICoreWebView2Environment10> environment;
        ComPtr<ICoreWebView2ControllerOptions> options;
        if (SUCCEEDED(environment_.As(&environment)) && SUCCEEDED(environment->CreateCoreWebView2ControllerOptions(&options))) {
            options->put_IsInPrivateModeEnabled(TRUE);
            environment->CreateCoreWebView2ControllerWithOptions(window_, options.Get(), created.Get());
        } else {
            environment_->CreateCoreWebView2Controller(window_, created.Get());
        }
    }

    void prepareView() {
        ComPtr<ICoreWebView2Settings> settings;
        view_->get_Settings(&settings);
        settings->put_AreDefaultContextMenusEnabled(FALSE);
        settings->put_IsStatusBarEnabled(FALSE);
        settings->put_IsZoomControlEnabled(FALSE);
        if (ComPtr<ICoreWebView2Settings3> keys; SUCCEEDED(settings.As(&keys))) keys->put_AreBrowserAcceleratorKeysEnabled(FALSE);
        if (ComPtr<ICoreWebView2Settings4> forms; SUCCEEDED(settings.As(&forms))) {
            forms->put_IsGeneralAutofillEnabled(FALSE);
            forms->put_IsPasswordAutosaveEnabled(FALSE);
        }

        EventRegistrationToken token;
        for (const auto* filter : {L"app://*", L"static://*", L"session://*"}) {
            view_->AddWebResourceRequestedFilter(filter, COREWEBVIEW2_WEB_RESOURCE_CONTEXT_ALL);
        }
        view_->add_WebResourceRequested(Callback<ICoreWebView2WebResourceRequestedEventHandler>(
            [this](ICoreWebView2*, ICoreWebView2WebResourceRequestedEventArgs* event) {
                ComPtr<ICoreWebView2WebResourceRequest> request;
                ComText url;
                event->get_Request(&request);
                request->get_Uri(&url);
                const auto resource = events_.resource(narrow(url.view()));
                ComPtr<IStream> body;
                body.Attach(SHCreateMemStream(resource.body.data(), static_cast<UINT>(resource.body.size())));
                ComPtr<ICoreWebView2WebResourceResponse> response;
                const auto headers = "Content-Type: " + resource.type + "\r\nAccess-Control-Allow-Origin: *\r\nCache-Control: no-store";
                environment_->CreateWebResourceResponse(body.Get(), resource.status, resource.status == 200 ? L"OK" : L"Not Found",
                                                        wide(headers).c_str(), &response);
                return event->put_Response(response.Get());
            }).Get(), &token);
        view_->add_WebMessageReceived(Callback<ICoreWebView2WebMessageReceivedEventHandler>(
            [this](ICoreWebView2*, ICoreWebView2WebMessageReceivedEventArgs* event) {
                ComText source, text;
                event->get_Source(&source);
                if (source.view().starts_with(L"app://ui/") && SUCCEEDED(event->TryGetWebMessageAsString(&text))) receive(narrow(text.view()), event);
                return S_OK;
            }).Get(), &token);
        view_->add_DocumentTitleChanged(Callback<ICoreWebView2DocumentTitleChangedEventHandler>([this](ICoreWebView2* view, IUnknown*) {
            ComText title;
            view->get_DocumentTitle(&title);
            SetWindowTextW(window_, std::wstring(title.view()).c_str());
            return S_OK;
        }).Get(), &token);
        view_->add_NewWindowRequested(Callback<ICoreWebView2NewWindowRequestedEventHandler>(
            [](ICoreWebView2*, ICoreWebView2NewWindowRequestedEventArgs* event) {
                ComText url;
                event->get_Uri(&url);
                openLink(url.view());
                return event->put_Handled(TRUE);
            }).Get(), &token);
        view_->add_NavigationStarting(Callback<ICoreWebView2NavigationStartingEventHandler>(
            [](ICoreWebView2*, ICoreWebView2NavigationStartingEventArgs* event) {
                ComText url;
                event->get_Uri(&url);
                if (url.view().starts_with(L"app://ui/")) return S_OK;
                openLink(url.view());
                return event->put_Cancel(TRUE);
            }).Get(), &token);
        view_->add_ContainsFullScreenElementChanged(Callback<ICoreWebView2ContainsFullScreenElementChangedEventHandler>(
            [this](ICoreWebView2* view, IUnknown*) {
                BOOL full = FALSE;
                view->get_ContainsFullScreenElement(&full);
                setFullScreen(full);
                return S_OK;
            }).Get(), &token);
        if (ComPtr<ICoreWebView2_4> downloads; SUCCEEDED(view_.As(&downloads))) {
            downloads->add_DownloadStarting(Callback<ICoreWebView2DownloadStartingEventHandler>(
                [this](ICoreWebView2*, ICoreWebView2DownloadStartingEventArgs* event) {
                    // The dialog runs its own message loop, which has to start outside of this event.
                    ComPtr<ICoreWebView2DownloadStartingEventArgs> download(event);
                    ComPtr<ICoreWebView2Deferral> deferral;
                    event->put_Handled(TRUE);
                    event->GetDeferral(&deferral);
                    post([this, download, deferral] {
                        ComText suggested;
                        download->get_ResultFilePath(&suggested);
                        const auto target = saveDialog(std::filesystem::path(suggested.view()).filename().wstring());
                        if (target) download->put_ResultFilePath(target->c_str());
                        else download->put_Cancel(TRUE);
                        deferral->Complete();
                    });
                    return S_OK;
                }).Get(), &token);
        }

        resize();
        view_->AddScriptToExecuteOnDocumentCreated(wide(events_.script).c_str(),
            Callback<ICoreWebView2AddScriptToExecuteOnDocumentCreatedCompletedHandler>([this](HRESULT, LPCWSTR) {
                return view_->Navigate(L"app://ui/index.html");
            }).Get());
    }

    void receive(const std::string& text, ICoreWebView2WebMessageReceivedEventArgs* event) {
        const auto message = Json::parse(text, nullptr, false);
        if (!message.is_object()) return;
        const auto type = message.value("type", "");
        if (type == "path") {
            ComPtr<ICoreWebView2WebMessageReceivedEventArgs> source(event);
            ComPtr<ICoreWebView2WebMessageReceivedEventArgs2> extended;
            ComPtr<ICoreWebView2ObjectCollectionView> objects;
            ComPtr<IUnknown> object;
            ComPtr<ICoreWebView2File> file;
            ComText path;
            if (SUCCEEDED(source.As(&extended)) && SUCCEEDED(extended->get_AdditionalObjects(&objects)) && objects &&
                SUCCEEDED(objects->GetValueAtIndex(0, &object)) && object && SUCCEEDED(object.As(&file))) file->get_Path(&path);
            send(Json{{"type", "path"}, {"id", message["id"]}, {"path", narrow(path.view())}}.dump());
        } else if (type == "tools") {
            view_->OpenDevToolsWindow();
        } else {
            events_.message(text);
        }
    }

    void setFullScreen(bool full) {
        if (full == fullScreen_) return;
        fullScreen_ = full;
        if (full) {
            GetWindowPlacement(window_, &placement_);
            MONITORINFO monitor{};
            monitor.cbSize = sizeof(monitor);
            GetMonitorInfoW(MonitorFromWindow(window_, MONITOR_DEFAULTTONEAREST), &monitor);
            SetWindowLongPtrW(window_, GWL_STYLE, WS_POPUP | WS_VISIBLE);
            const auto& area = monitor.rcMonitor;
            SetWindowPos(window_, HWND_TOP, area.left, area.top, area.right - area.left, area.bottom - area.top, SWP_FRAMECHANGED);
        } else {
            SetWindowLongPtrW(window_, GWL_STYLE, WS_OVERLAPPEDWINDOW | WS_VISIBLE);
            SetWindowPlacement(window_, &placement_);
            SetWindowPos(window_, nullptr, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_FRAMECHANGED);
        }
    }

    void resize() const {
        if (!controller_) return;
        RECT area{};
        GetClientRect(window_, &area);
        controller_->put_Bounds(area);
    }

    static LRESULT CALLBACK handle(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
        if (message == WM_NCCREATE) {
            SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(reinterpret_cast<CREATESTRUCTW*>(lParam)->lpCreateParams));
        }
        auto* self = reinterpret_cast<WindowsWindow*>(GetWindowLongPtrW(window, GWLP_USERDATA));
        switch (message) {
            case runTask: {
                const std::unique_ptr<std::function<void()>> task(reinterpret_cast<std::function<void()>*>(lParam));
                (*task)();
                return 0;
            }
            case WM_SIZE:
                if (self) self->resize();
                return 0;
            case WM_MOVE:
                if (self && self->controller_) self->controller_->NotifyParentWindowPositionChanged();
                return 0;
            case WM_SETFOCUS:
                if (self && self->controller_) self->controller_->MoveFocus(COREWEBVIEW2_MOVE_FOCUS_REASON_PROGRAMMATIC);
                return 0;
            case WM_GETMINMAXINFO:
                reinterpret_cast<MINMAXINFO*>(lParam)->ptMinTrackSize.x = MulDiv(560, static_cast<int>(GetDpiForWindow(window)), USER_DEFAULT_SCREEN_DPI);
                return 0;
            case WM_DPICHANGED: {
                const auto& area = *reinterpret_cast<RECT*>(lParam);
                SetWindowPos(window, nullptr, area.left, area.top, area.right - area.left, area.bottom - area.top, SWP_NOZORDER | SWP_NOACTIVATE);
                return 0;
            }
            case WM_CLOSE:
                // Keep the window object until run() returns, since other threads still post to it.
                ShowWindow(window, SW_HIDE);
                PostQuitMessage(0);
                return 0;
            default: return DefWindowProcW(window, message, wParam, lParam);
        }
    }

    WindowEvents events_;
    HWND window_ = nullptr;
    ComPtr<ICoreWebView2Environment> environment_;
    ComPtr<ICoreWebView2Controller> controller_;
    ComPtr<ICoreWebView2> view_;
    std::string failure_;
    bool fullScreen_ = false;
    WINDOWPLACEMENT placement_{sizeof(WINDOWPLACEMENT)};
};

} // namespace

std::unique_ptr<Window> Window::create(WindowEvents events) {
    return std::make_unique<WindowsWindow>(std::move(events));
}

void showError(std::string_view message) {
    MessageBoxW(nullptr, wide(message).c_str(), L"Something went wrong", MB_OK | MB_ICONERROR);
}

} // namespace fast_chunk
