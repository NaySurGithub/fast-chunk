#include "window.h"

#import <Cocoa/Cocoa.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>
#import <WebKit/WebKit.h>

#include <nlohmann/json.hpp>

#include <mutex>

namespace {

using Json = nlohmann::ordered_json;

NSString* text(std::string_view value) {
    return [[NSString alloc] initWithBytes:value.data() length:value.size() encoding:NSUTF8StringEncoding];
}

} // namespace

@interface FastChunkView : WKWebView
@property(nonatomic, copy) void (^dropped)(NSArray<NSURL*>*);
@end

@implementation FastChunkView
- (BOOL)performDragOperation:(id<NSDraggingInfo>)sender {
    NSArray<NSURL*>* urls = [sender.draggingPasteboard readObjectsForClasses:@[NSURL.class]
                                                                     options:@{NSPasteboardURLReadingFileURLsOnlyKey: @YES}];
    if (urls.count > 0) self.dropped(urls);
    return [super performDragOperation:sender];
}

- (void)willOpenMenu:(NSMenu*)menu withEvent:(NSEvent*)event {
    // The interface has no context menus.
    [menu removeAllItems];
}
@end

@interface FastChunkDelegate : NSObject <NSApplicationDelegate, NSWindowDelegate, WKNavigationDelegate, WKUIDelegate,
                                         WKScriptMessageHandler, WKURLSchemeHandler, WKDownloadDelegate>
@property(nonatomic) fast_chunk::WindowEvents events;
@property(nonatomic, strong) NSWindow* window;
@property(nonatomic, strong) FastChunkView* view;
// The files which the user picked or dropped last.
@property(nonatomic, copy) NSArray<NSURL*>* files;
@property(nonatomic, strong) NSHashTable<id<WKURLSchemeTask>>* tasks;
@end

@implementation FastChunkDelegate

- (void)createWindow {
    self.tasks = [NSHashTable hashTableWithOptions:NSPointerFunctionsObjectPointerPersonality];
    WKWebViewConfiguration* configuration = [WKWebViewConfiguration new];
    configuration.websiteDataStore = WKWebsiteDataStore.nonPersistentDataStore;
    for (NSString* scheme in @[@"app", @"static", @"session"]) [configuration setURLSchemeHandler:self forURLScheme:scheme];
    [configuration.userContentController addScriptMessageHandler:self name:@"fastChunk"];
    [configuration.userContentController addUserScript:[[WKUserScript alloc] initWithSource:text(self.events.script)
                                                                             injectionTime:WKUserScriptInjectionTimeAtDocumentStart
                                                                          forMainFrameOnly:YES]];
    configuration.preferences.elementFullscreenEnabled = YES;

    self.window = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 1280, 800)
                                              styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                                                        NSWindowStyleMaskMiniaturizable | NSWindowStyleMaskResizable
                                                backing:NSBackingStoreBuffered
                                                  defer:NO];
    // Like the previous application, the size includes the title bar.
    [self.window setFrame:NSMakeRect(0, 0, 1280, 800) display:NO];
    self.window.minSize = NSMakeSize(560, 0);
    self.window.title = @"Chunker";
    self.window.delegate = self;
    self.window.releasedWhenClosed = NO;
    self.window.tabbingMode = NSWindowTabbingModeDisallowed;

    self.view = [[FastChunkView alloc] initWithFrame:self.window.contentView.bounds configuration:configuration];
    self.view.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
    self.view.navigationDelegate = self;
    self.view.UIDelegate = self;
    if (@available(macOS 13.3, *)) self.view.inspectable = YES;
    __weak FastChunkDelegate* weakSelf = self;
    self.view.dropped = ^(NSArray<NSURL*>* urls) { weakSelf.files = urls; };
    [self.window.contentView addSubview:self.view];
    [self.view loadRequest:[NSURLRequest requestWithURL:[NSURL URLWithString:@"app://ui/index.html"]]];
    [self.window center];
    [self.window makeKeyAndOrderFront:nil];
}

- (void)createMenu {
    NSMenu* bar = [NSMenu new];
    const auto add = [&](NSString* title) {
        NSMenuItem* item = [bar addItemWithTitle:title action:nil keyEquivalent:@""];
        item.submenu = [[NSMenu alloc] initWithTitle:title];
        return item.submenu;
    };
    NSMenu* application = add(@"Fast-chunk");
    [application addItemWithTitle:@"About Fast-chunk" action:@selector(orderFrontStandardAboutPanel:) keyEquivalent:@""];
    [application addItem:NSMenuItem.separatorItem];
    [application addItemWithTitle:@"Hide Fast-chunk" action:@selector(hide:) keyEquivalent:@"h"];
    [application addItemWithTitle:@"Quit Fast-chunk" action:@selector(terminate:) keyEquivalent:@"q"];
    NSMenu* edit = add(@"Edit");
    [edit addItemWithTitle:@"Undo" action:@selector(undo:) keyEquivalent:@"z"];
    [edit addItemWithTitle:@"Redo" action:@selector(redo:) keyEquivalent:@"Z"];
    [edit addItem:NSMenuItem.separatorItem];
    [edit addItemWithTitle:@"Cut" action:@selector(cut:) keyEquivalent:@"x"];
    [edit addItemWithTitle:@"Copy" action:@selector(copy:) keyEquivalent:@"c"];
    [edit addItemWithTitle:@"Paste" action:@selector(paste:) keyEquivalent:@"v"];
    [edit addItemWithTitle:@"Select All" action:@selector(selectAll:) keyEquivalent:@"a"];
    NSMenu* window = add(@"Window");
    [window addItemWithTitle:@"Minimize" action:@selector(performMiniaturize:) keyEquivalent:@"m"];
    [window addItemWithTitle:@"Close" action:@selector(performClose:) keyEquivalent:@"w"];
    NSApp.mainMenu = bar;
    NSApp.windowsMenu = window;
}

- (void)applicationWillFinishLaunching:(NSNotification*)notification {
    [self createMenu];
}

- (void)applicationDidFinishLaunching:(NSNotification*)notification {
    [self createWindow];
    [NSApp activateIgnoringOtherApps:YES];
}

- (BOOL)applicationShouldTerminateAfterLastWindowClosed:(NSApplication*)application {
    return YES;
}

- (void)applicationWillTerminate:(NSNotification*)notification {
    self.events.closed();
}

// MARK: Messages

- (void)userContentController:(WKUserContentController*)controller didReceiveScriptMessage:(WKScriptMessage*)message {
    if (![message.body isKindOfClass:NSString.class] || ![message.frameInfo.securityOrigin.protocol isEqualToString:@"app"]) return;
    const std::string body = [message.body UTF8String];
    const auto parsed = Json::parse(body, nullptr, false);
    if (!parsed.is_object()) return;
    if (parsed.value("type", "") == "path") {
        // The page knows the name and the path below the picked folder, such as "/World/level.dat".
        NSString* path = text(parsed.value("path", ""));
        NSString* found = @"";
        for (NSURL* file in self.files) {
            NSString* root = [@"/" stringByAppendingString:file.lastPathComponent.precomposedStringWithCanonicalMapping];
            NSString* normalized = path.precomposedStringWithCanonicalMapping;
            if (![normalized isEqualToString:root] && ![normalized hasPrefix:[root stringByAppendingString:@"/"]]) continue;
            found = [file.path stringByAppendingString:[normalized substringFromIndex:root.length]];
            break;
        }
        [self send:Json{{"type", "path"}, {"id", parsed["id"]}, {"path", found.UTF8String}}.dump()];
        return;
    }
    self.events.message(body);
}

- (void)send:(std::string)json {
    [self.view evaluateJavaScript:text("window.fastChunkReceive?.(" + json + ")") completionHandler:nil];
}

// MARK: Pages

- (void)webView:(WKWebView*)view startURLSchemeTask:(id<WKURLSchemeTask>)task {
    [self.tasks addObject:task];
    const std::string url = task.request.URL.absoluteString.UTF8String;
    const auto load = self.events.resource;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        const auto resource = load(url);
        NSData* body = [NSData dataWithBytes:resource.body.data() length:resource.body.size()];
        NSDictionary* headers = @{@"Content-Type": text(resource.type), @"Access-Control-Allow-Origin": @"*",
                                  @"Content-Length": [NSString stringWithFormat:@"%lu", body.length], @"Cache-Control": @"no-store"};
        NSHTTPURLResponse* response = [[NSHTTPURLResponse alloc] initWithURL:task.request.URL statusCode:resource.status
                                                                 HTTPVersion:@"HTTP/1.1" headerFields:headers];
        dispatch_async(dispatch_get_main_queue(), ^{
            if (![self.tasks containsObject:task]) return;
            [self.tasks removeObject:task];
            [task didReceiveResponse:response];
            [task didReceiveData:body];
            [task didFinish];
        });
    });
}

- (void)webView:(WKWebView*)view stopURLSchemeTask:(id<WKURLSchemeTask>)task {
    [self.tasks removeObject:task];
}

- (void)webView:(WKWebView*)view decidePolicyForNavigationAction:(WKNavigationAction*)action
                                                 decisionHandler:(void (^)(WKNavigationActionPolicy))decide {
    if (action.shouldPerformDownload) return decide(WKNavigationActionPolicyDownload);
    NSString* scheme = action.request.URL.scheme;
    if ([scheme isEqualToString:@"app"] || [scheme isEqualToString:@"about"]) return decide(WKNavigationActionPolicyAllow);
    if ([scheme isEqualToString:@"https"]) [NSWorkspace.sharedWorkspace openURL:action.request.URL];
    decide(WKNavigationActionPolicyCancel);
}

- (WKWebView*)webView:(WKWebView*)view createWebViewWithConfiguration:(WKWebViewConfiguration*)configuration
    forNavigationAction:(WKNavigationAction*)action windowFeatures:(WKWindowFeatures*)features {
    // Links open in the browser of the user.
    if ([action.request.URL.scheme isEqualToString:@"https"]) [NSWorkspace.sharedWorkspace openURL:action.request.URL];
    return nil;
}

- (void)webViewWebContentProcessDidTerminate:(WKWebView*)view {
    [view reload];
}

// MARK: Files

- (void)webView:(WKWebView*)view runOpenPanelWithParameters:(WKOpenPanelParameters*)parameters
    initiatedByFrame:(WKFrameInfo*)frame completionHandler:(void (^)(NSArray<NSURL*>*))complete {
    NSOpenPanel* panel = [NSOpenPanel openPanel];
    panel.canChooseDirectories = parameters.allowsDirectories;
    panel.canChooseFiles = !parameters.allowsDirectories;
    if (!parameters.allowsDirectories) {
        NSMutableArray<UTType*>* types = [NSMutableArray new];
        for (NSString* extension in @[@"zip", @"mcworld", @"mctemplate", @"tar", @"gz", @"tgz", @"br", @"tbr", @"schem", @"schematic", @"json"]) {
            if (UTType* type = [UTType typeWithFilenameExtension:extension]) [types addObject:type];
        }
        panel.allowedContentTypes = types;
    }
    [panel beginSheetModalForWindow:self.window completionHandler:^(NSModalResponse response) {
        if (response == NSModalResponseOK) self.files = panel.URLs;
        complete(response == NSModalResponseOK ? panel.URLs : nil);
    }];
}

- (void)chooseSaveFile:(NSString*)name completion:(void (^)(NSURL*))complete {
    NSSavePanel* panel = [NSSavePanel savePanel];
    panel.nameFieldStringValue = name;
    [panel beginSheetModalForWindow:self.window completionHandler:^(NSModalResponse response) {
        complete(response == NSModalResponseOK ? panel.URL : nil);
    }];
}

- (void)webView:(WKWebView*)view navigationAction:(WKNavigationAction*)action didBecomeDownload:(WKDownload*)download {
    download.delegate = self;
}

- (void)download:(WKDownload*)download decideDestinationUsingResponse:(NSURLResponse*)response
    suggestedFilename:(NSString*)name completionHandler:(void (^)(NSURL*))complete {
    [self chooseSaveFile:name completion:^(NSURL* url) {
        // WebKit refuses to replace files, which the user has already confirmed.
        if (url) [NSFileManager.defaultManager removeItemAtURL:url error:nil];
        complete(url);
    }];
}

@end

namespace fast_chunk {
namespace {

class MacWindow final : public Window {
public:
    explicit MacWindow(WindowEvents events) : delegate_([FastChunkDelegate new]) {
        [NSApplication sharedApplication];
        delegate_.events = std::move(events);
        NSApp.delegate = delegate_;
        [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
    }

    void run() override { [NSApp run]; }

    void send(std::string json) override {
        FastChunkDelegate* delegate = delegate_;
        dispatch_async(dispatch_get_main_queue(), ^{ [delegate send:json]; });
    }

    void chooseSaveFile(std::string name, std::function<void(std::optional<std::filesystem::path>)> chosen) override {
        FastChunkDelegate* delegate = delegate_;
        dispatch_async(dispatch_get_main_queue(), ^{
            [delegate chooseSaveFile:text(name) completion:^(NSURL* url) {
                chosen(url ? std::optional<std::filesystem::path>(url.fileSystemRepresentation) : std::nullopt);
            }];
        });
    }

private:
    FastChunkDelegate* delegate_;
};

} // namespace

std::unique_ptr<Window> Window::create(WindowEvents events) {
    return std::make_unique<MacWindow>(std::move(events));
}

void showError(std::string_view message) {
    [NSApplication sharedApplication];
    NSAlert* alert = [NSAlert new];
    alert.messageText = @"Something went wrong";
    alert.informativeText = text(message);
    [alert runModal];
}

} // namespace fast_chunk
