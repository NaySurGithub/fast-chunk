#include "window.h"

#include "session.h"

#include <gtk/gtk.h>
#include <webkit2/webkit2.h>

#include <atomic>
#include <iostream>
#include <stdexcept>

namespace fast_chunk {
namespace {

using Json = nlohmann::ordered_json;

// GTK returns text which the caller has to free.
std::string takeText(char* text) {
    std::string copy(text ? text : "");
    g_free(text);
    return copy;
}

void openLink(const char* url) {
    if (g_str_has_prefix(url, "https://")) gtk_show_uri_on_window(nullptr, url, GDK_CURRENT_TIME, nullptr);
}

// The macros of GTK cannot hold a lambda.
template <typename Handler>
void connect(gpointer object, const char* signal, Handler handler, gpointer data) {
    g_signal_connect_data(object, signal, reinterpret_cast<GCallback>(+handler), data, nullptr, GConnectFlags{});
}

class LinuxWindow final : public Window {
public:
    explicit LinuxWindow(WindowEvents events) : events_(std::move(events)) {
        if (!gtk_init_check(nullptr, nullptr)) throw std::runtime_error("Cannot open a window");
        window_ = GTK_WINDOW(gtk_window_new(GTK_WINDOW_TOPLEVEL));
        gtk_window_set_title(window_, "Chunker...");
        gtk_window_set_default_size(window_, 1280, 800);
        gtk_window_set_position(window_, GTK_WIN_POS_CENTER);
        GdkGeometry limits{};
        limits.min_width = 560;
        gtk_window_set_geometry_hints(window_, nullptr, &limits, GDK_HINT_MIN_SIZE);
        if (const auto icon = events_.resource("app://ui/favicon.png"); icon.status == 200) {
            auto* loader = gdk_pixbuf_loader_new();
            if (gdk_pixbuf_loader_write(loader, icon.body.data(), icon.body.size(), nullptr) && gdk_pixbuf_loader_close(loader, nullptr)) {
                gtk_window_set_icon(window_, gdk_pixbuf_loader_get_pixbuf(loader));
            }
            g_object_unref(loader);
        }

        auto* data = webkit_website_data_manager_new_ephemeral();
        auto* context = webkit_web_context_new_with_website_data_manager(data);
        auto* security = webkit_web_context_get_security_manager(context);
        for (const auto* scheme : {"app", "static", "session"}) {
            webkit_web_context_register_uri_scheme(context, scheme, [](WebKitURISchemeRequest* request, gpointer self) {
                static_cast<LinuxWindow*>(self)->load(request);
            }, this, nullptr);
            webkit_security_manager_register_uri_scheme_as_secure(security, scheme);
            webkit_security_manager_register_uri_scheme_as_cors_enabled(security, scheme);
        }
        connect(context, "download-started", [](WebKitWebContext*, WebKitDownload* download, gpointer self) {
            connect(download, "decide-destination", [](WebKitDownload* download, char* name, gpointer self) -> gboolean {
                if (const auto target = static_cast<LinuxWindow*>(self)->saveDialog(name)) {
                    webkit_download_set_allow_overwrite(download, TRUE);
                    webkit_download_set_destination(download, takeText(g_filename_to_uri(target->c_str(), nullptr, nullptr)).c_str());
                } else {
                    webkit_download_cancel(download);
                }
                return TRUE;
            }, self);
        }, this);

        auto* content = webkit_user_content_manager_new();
        auto* script = webkit_user_script_new(events_.script.c_str(), WEBKIT_USER_CONTENT_INJECT_TOP_FRAME,
                                              WEBKIT_USER_SCRIPT_INJECT_AT_DOCUMENT_START, nullptr, nullptr);
        webkit_user_content_manager_add_script(content, script);
        webkit_user_script_unref(script);
        connect(content, "script-message-received::fastChunk", [](WebKitUserContentManager*, WebKitJavascriptResult* result, gpointer self) {
            static_cast<LinuxWindow*>(self)->receive(takeText(jsc_value_to_string(webkit_javascript_result_get_js_value(result))));
        }, this);
        webkit_user_content_manager_register_script_message_handler(content, "fastChunk");

        view_ = WEBKIT_WEB_VIEW(g_object_new(WEBKIT_TYPE_WEB_VIEW, "web-context", context, "user-content-manager", content, nullptr));
        webkit_settings_set_enable_developer_extras(webkit_web_view_get_settings(view_), TRUE);
        connect(view_, "context-menu", [](WebKitWebView*, WebKitContextMenu*, GdkEvent*, WebKitHitTestResult*, gpointer) -> gboolean {
            return TRUE; // The interface has no context menus.
        }, nullptr);
        connect(view_, "decide-policy", [](WebKitWebView*, WebKitPolicyDecision* decision, WebKitPolicyDecisionType type, gpointer) -> gboolean {
            if (type == WEBKIT_POLICY_DECISION_TYPE_RESPONSE) return FALSE;
            auto* action = webkit_navigation_policy_decision_get_navigation_action(WEBKIT_NAVIGATION_POLICY_DECISION(decision));
            const auto* url = webkit_uri_request_get_uri(webkit_navigation_action_get_request(action));
            if (g_str_has_prefix(url, "app://ui/") || g_str_has_prefix(url, "blob:") || g_str_has_prefix(url, "about:")) return FALSE;
            openLink(url);
            webkit_policy_decision_ignore(decision);
            return TRUE;
        }, nullptr);
        connect(view_, "run-file-chooser", [](WebKitWebView*, WebKitFileChooserRequest* request, gpointer self) -> gboolean {
            const auto file = static_cast<LinuxWindow*>(self)->openDialog(GTK_FILE_CHOOSER_ACTION_OPEN);
            if (!file) {
                webkit_file_chooser_request_cancel(request);
                return TRUE;
            }
            const char* files[]{file->c_str(), nullptr};
            webkit_file_chooser_request_select_files(request, files);
            return TRUE;
        }, this);
        connect(view_, "drag-data-received", [](GtkWidget*, GdkDragContext*, gint, gint, GtkSelectionData* data, guint, guint, gpointer self) {
            auto** links = gtk_selection_data_get_uris(data);
            if (!links) return;
            auto& files = static_cast<LinuxWindow*>(self)->files_;
            files.clear();
            for (auto** link = links; *link; ++link) {
                if (auto path = takeText(g_filename_from_uri(*link, nullptr, nullptr)); !path.empty()) files.emplace_back(path);
            }
            g_strfreev(links);
        }, this);
        connect(view_, "notify::title", [](WebKitWebView* view, GParamSpec*, gpointer window) {
            if (const auto* title = webkit_web_view_get_title(view); title && *title) gtk_window_set_title(GTK_WINDOW(window), title);
        }, window_);
        connect(window_, "delete-event", [](GtkWidget* window, GdkEvent*, gpointer) -> gboolean {
            gtk_widget_hide(window);
            gtk_main_quit();
            return TRUE;
        }, nullptr);
        gtk_container_add(GTK_CONTAINER(window_), GTK_WIDGET(view_));
        g_object_unref(content);
        g_object_unref(data);
    }

    void run() override {
        webkit_web_view_load_uri(view_, "app://ui/index.html");
        gtk_widget_show_all(GTK_WIDGET(window_));
        gtk_main();
        running_ = false;
        events_.closed();
    }

    void send(std::string json) override {
        post([this, json = std::move(json)] {
            const auto script = "window.fastChunkReceive?.(" + json + ")";
            webkit_web_view_evaluate_javascript(view_, script.c_str(), static_cast<gssize>(script.size()), nullptr, nullptr, nullptr, nullptr, nullptr);
        });
    }

    void chooseSaveFile(std::string name, std::function<void(std::optional<std::filesystem::path>)> chosen) override {
        post([this, name = std::move(name), chosen = std::move(chosen)] { chosen(saveDialog(name)); });
    }

private:
    void post(std::function<void()> task) {
        if (!running_) return;
        g_idle_add_full(G_PRIORITY_DEFAULT, [](gpointer data) -> gboolean {
            (*static_cast<std::function<void()>*>(data))();
            return G_SOURCE_REMOVE;
        }, new std::function<void()>(std::move(task)), [](gpointer data) { delete static_cast<std::function<void()>*>(data); });
    }

    std::optional<std::filesystem::path> runDialog(GtkFileChooserNative* dialog) {
        std::optional<std::filesystem::path> path;
        if (gtk_native_dialog_run(GTK_NATIVE_DIALOG(dialog)) == GTK_RESPONSE_ACCEPT) {
            path = takeText(gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(dialog)));
        }
        g_object_unref(dialog);
        return path;
    }

    std::optional<std::filesystem::path> saveDialog(const std::string& name) {
        auto* dialog = gtk_file_chooser_native_new("Save", window_, GTK_FILE_CHOOSER_ACTION_SAVE, nullptr, nullptr);
        gtk_file_chooser_set_current_name(GTK_FILE_CHOOSER(dialog), name.c_str());
        gtk_file_chooser_set_do_overwrite_confirmation(GTK_FILE_CHOOSER(dialog), TRUE);
        return runDialog(dialog);
    }

    std::optional<std::filesystem::path> openDialog(GtkFileChooserAction action) {
        auto path = runDialog(gtk_file_chooser_native_new("Open", window_, action, nullptr, nullptr));
        if (path) files_ = {*path};
        return path;
    }

    void load(WebKitURISchemeRequest* request) {
        const auto resource = events_.resource(webkit_uri_scheme_request_get_uri(request));
        auto* bytes = g_bytes_new(resource.body.data(), resource.body.size());
        auto* stream = g_memory_input_stream_new_from_bytes(bytes);
        auto* response = webkit_uri_scheme_response_new(stream, static_cast<gint64>(resource.body.size()));
        webkit_uri_scheme_response_set_status(response, static_cast<guint>(resource.status), nullptr);
        webkit_uri_scheme_response_set_content_type(response, resource.type.c_str());
        auto* headers = soup_message_headers_new(SOUP_MESSAGE_HEADERS_RESPONSE);
        soup_message_headers_append(headers, "Access-Control-Allow-Origin", "*");
        webkit_uri_scheme_response_set_http_headers(response, headers);
        webkit_uri_scheme_request_finish_with_response(request, response);
        g_object_unref(response);
        g_object_unref(stream);
        g_bytes_unref(bytes);
    }

    void receive(const std::string& text) {
        const auto message = Json::parse(text, nullptr, false);
        if (!message.is_object()) return;
        const auto type = message.value("type", "");
        if (type == "path") {
            // The page knows the name and the path below the chosen folder, such as "/World/level.dat".
            const auto path = message.value("path", "");
            std::string found;
            for (const auto& file : files_) {
                const auto root = "/" + pathToUtf8(file.filename());
                if (path == root || path.starts_with(root + "/")) found = pathToUtf8(file) + path.substr(root.size());
            }
            send(Json{{"type", "path"}, {"id", message["id"]}, {"path", found}}.dump());
        } else if (type == "folder") {
            // A nested loop inside the handler of the page would block it.
            post([this, id = message["id"]] {
                Json folder;
                if (const auto path = openDialog(GTK_FILE_CHOOSER_ACTION_SELECT_FOLDER)) {
                    folder = {{"name", pathToUtf8(path->filename())}, {"files", Json::array()}};
                    std::error_code error;
                    for (const auto& entry : std::filesystem::directory_iterator(*path, error)) {
                        folder["files"].push_back(pathToUtf8(entry.path().filename()));
                    }
                    // The interface treats a single file as an archive.
                    while (folder["files"].size() < 2) folder["files"].push_back("");
                }
                send(Json{{"type", "path"}, {"id", id}, {"path", folder}}.dump(-1, ' ', false, Json::error_handler_t::replace));
            });
        } else if (type == "tools") {
            webkit_web_inspector_show(webkit_web_view_get_inspector(view_));
        } else {
            events_.message(text);
        }
    }

    WindowEvents events_;
    GtkWindow* window_ = nullptr;
    WebKitWebView* view_ = nullptr;
    std::vector<std::filesystem::path> files_;
    std::atomic<bool> running_ = true;
};

} // namespace

std::unique_ptr<Window> Window::create(WindowEvents events) {
    return std::make_unique<LinuxWindow>(std::move(events));
}

void showError(std::string_view message) {
    std::cerr << message << '\n';
    if (!gtk_init_check(nullptr, nullptr)) return;
    auto* dialog = gtk_message_dialog_new(nullptr, GTK_DIALOG_MODAL, GTK_MESSAGE_ERROR, GTK_BUTTONS_CLOSE, "Something went wrong");
    gtk_message_dialog_format_secondary_text(GTK_MESSAGE_DIALOG(dialog), "%s", std::string(message).c_str());
    gtk_dialog_run(GTK_DIALOG(dialog));
    gtk_widget_destroy(dialog);
}

} // namespace fast_chunk
