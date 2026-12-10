// Carrier's native side on macOS: the window, the webviews, the carrier:// scheme handler and page messages.
// Everything with logic is JavaScript (shell/): this file only gives it a small set of primitives.
//
//   carrierWindow({ title, width, height }) -> window id
//   carrierView(windowId, url, { x, y, width, height }) -> view id   (a WKWebView in the window)
//   carrierLoad(viewId, url)
//   carrierFrame(viewId, { x, y, width, height })
//   carrierSend(viewId, message)                     (a string; delivered to the page as a 'carrier' event)
//   carrierQuit(code)
// The shell defines:
//   carrierRequest({ view, method, url, headers, body }) -> { status, headers, body } or a Promise of it
//       answers every carrier:// request from a page (fetch, documents, scripts, images) without a socket
//   carrierMessage(viewId, message)                  page -> shell (window.webkit.messageHandlers.carrier.postMessage)
#import <Cocoa/Cocoa.h>
#import <JavaScriptCore/JavaScriptCore.h>
#import <WebKit/WebKit.h>
#import <dlfcn.h>
#import <CoreServices/CoreServices.h>

// WebKit's feature switches (WebKit's own, not public): WebGPU is in macOS 15's WebKit but off for apps by default.
@interface WKPreferences (CarrierFeatures)
+ (NSArray *)_features;
- (void)_setEnabled:(BOOL)value forFeature:(id)feature;
@end

@interface Carrier : NSObject <NSApplicationDelegate, NSWindowDelegate, WKURLSchemeHandler, WKScriptMessageHandler, WKNavigationDelegate, WKUIDelegate, WKDownloadDelegate>
@property(nonatomic) JSContext *context;
@property(nonatomic) NSMutableDictionary<NSNumber *, NSWindow *> *windows;
@property(nonatomic) NSMutableDictionary<NSNumber *, WKWebView *> *views;
@property(nonatomic) NSMapTable<id<WKURLSchemeTask>, NSNumber *> *live;
@property(nonatomic) NSInteger next;
@property(nonatomic, copy) NSString *entry;
// Addresses macOS handed us (links from other apps) before the shell was running.
@property(nonatomic) NSMutableArray<NSString *> *pendingURLs;
// Native slots: a view id -> { stop, canClose } of the library whose view was attached to it. Libraries stay loaded.
@property(nonatomic) NSMutableDictionary<NSNumber *, NSArray<NSValue *> *> *natives;
@property(nonatomic) NSMapTable<NSView *, NSNumber *> *nativeVisibility;
@property(nonatomic) NSMutableDictionary<NSNumber *, NSButton *> *presentationButtons;
@property(nonatomic) NSMutableSet<NSNumber *> *presentationOwnsFullScreen;
@property(nonatomic) NSMutableSet<NSNumber *> *fullScreenTransitions;
// File watches: id -> the FSEvents stream (as an NSValue) and its callback.
@property(nonatomic) NSMutableDictionary<NSNumber *, NSArray *> *watches;
// Downloads in progress: where each is being saved.
@property(nonatomic) NSMapTable<WKDownload *, NSString *> *downloads;
@end

static void releaseData(void *bytes, void *data) { (void)bytes; CFRelease(data); }

static NSData *bodyData(JSValue *body) {
    if (!body || body.isUndefined || body.isNull) return [NSData data];
    if (body.isString) return [body.toString dataUsingEncoding:NSUTF8StringEncoding];
    JSContextRef ctx = body.context.JSGlobalContextRef;
    JSValueRef ref = body.JSValueRef;
    if (JSValueGetTypedArrayType(ctx, ref, NULL) == kJSTypedArrayTypeUint8Array) {
        JSObjectRef object = JSValueToObject(ctx, ref, NULL);
        size_t length = JSObjectGetTypedArrayByteLength(ctx, object, NULL);
        size_t offset = JSObjectGetTypedArrayByteOffset(ctx, object, NULL);
        const uint8_t *bytes = JSObjectGetTypedArrayBytesPtr(ctx, object, NULL);
        return [NSData dataWithBytes:bytes + offset length:length];
    }
    return [body.toString dataUsingEncoding:NSUTF8StringEncoding];
}

static Carrier *current;

// FSEvents names the paths that changed; those at or under the watched path reach its callback, on the main queue.
static void watchChanged(ConstFSEventStreamRef stream, void *info, size_t count, void *paths,
                         const FSEventStreamEventFlags *flags, const FSEventStreamEventId *ids) {
    NSArray *box = (__bridge NSArray *)info;
    NSNumber *id = box[0];
    NSString *target = box[1];
    NSArray *watch = current.watches[id];
    if (!watch) return;
    JSValue *callback = watch[1];
    for (NSString *changed in (__bridge NSArray *)paths) {
        NSString *path = changed.stringByStandardizingPath;
        if ([path isEqualToString:target] || [path hasPrefix:[target stringByAppendingString:@"/"]])
            [callback callWithArguments:@[path]];
    }
}

// ---- Services: an app's host started when a view first opens its address (as on Windows) ----------------------------
// CARRIER_ENV's "services" names a JSON list: [{ "origin", "program", "args", "env", "data", "folders" }]. In its strings
// {here} is that file's folder, {data} the app's data folder (~/Library/Application Support/Carrier/<data>, made when it
// starts), {appData} the folder above it and {home} the user's folder. A view waits until the host prints its first line
// (its origin: it is mounted), then loads. The host's errors go to {data}/host.log. An app that ends is started again by
// the next view to open it; every app is stopped when Carrier quits.
@interface CarrierService : NSObject
@property(nonatomic, copy) NSString *origin, *program, *data, *log;
@property(nonatomic) NSArray<NSString *> *args, *folders;
@property(nonatomic) NSDictionary<NSString *, NSString *> *env;
@property(nonatomic) NSTask *task;
@property(nonatomic) BOOL ready;
@property(nonatomic) NSMutableArray<NSArray *> *waiting;   // [view, url]
@end
@implementation CarrierService
@end
static NSMutableArray<CarrierService *> *carrierServices;

static NSString *carrierExpand(NSString *text, NSString *here, NSString *data, NSString *appData) {
    return [[[[text stringByReplacingOccurrencesOfString:@"{here}" withString:here]
        stringByReplacingOccurrencesOfString:@"{data}" withString:data]
        stringByReplacingOccurrencesOfString:@"{appData}" withString:appData]
        stringByReplacingOccurrencesOfString:@"{home}" withString:NSHomeDirectory()];
}

static void carrierReadServices(NSString *path) {
    carrierServices = [NSMutableArray array];
    NSData *bytes = [NSData dataWithContentsOfFile:path];
    NSArray *list = bytes ? [NSJSONSerialization JSONObjectWithData:bytes options:0 error:nil] : nil;
    if (![list isKindOfClass:NSArray.class]) { fprintf(stderr, "carrier: no services list at %s\n", path.UTF8String); return; }
    NSString *here = path.stringByDeletingLastPathComponent;
    const char *appDataEnv = getenv("CARRIER_DATA_DIR");
    NSString *appData = appDataEnv && *appDataEnv
        ? [NSString stringWithUTF8String:appDataEnv]
        : [NSHomeDirectory() stringByAppendingPathComponent:@"Library/Application Support/Carrier"];
    for (NSDictionary *entry in list) {
        if (![entry isKindOfClass:NSDictionary.class] || ![entry[@"origin"] isKindOfClass:NSString.class] ||
            ![entry[@"program"] isKindOfClass:NSString.class] || ![entry[@"data"] isKindOfClass:NSString.class]) continue;
        CarrierService *svc = [CarrierService new];
        svc.origin = entry[@"origin"];
        svc.data = [appData stringByAppendingPathComponent:entry[@"data"]];
        svc.log = [svc.data stringByAppendingPathComponent:@"host.log"];
        svc.program = carrierExpand(entry[@"program"], here, svc.data, appData);
        NSMutableArray *args = [NSMutableArray array];
        for (id arg in entry[@"args"] ?: @[]) if ([arg isKindOfClass:NSString.class]) [args addObject:carrierExpand(arg, here, svc.data, appData)];
        svc.args = args;
        NSMutableArray *folders = [NSMutableArray array];
        for (id folder in entry[@"folders"] ?: @[]) if ([folder isKindOfClass:NSString.class]) [folders addObject:carrierExpand(folder, here, svc.data, appData)];
        svc.folders = folders;
        NSMutableDictionary *env = [NSMutableDictionary dictionary];
        NSDictionary *declared = [entry[@"env"] isKindOfClass:NSDictionary.class] ? entry[@"env"] : @{};
        for (NSString *key in declared) if ([declared[key] isKindOfClass:NSString.class]) env[key] = carrierExpand(declared[key], here, svc.data, appData);
        svc.env = env;
        svc.waiting = [NSMutableArray array];
        [carrierServices addObject:svc];
    }
}

static CarrierService *carrierServiceFor(NSString *url) {
    for (CarrierService *svc in carrierServices) {
        NSUInteger n = svc.origin.length;
        if ([url hasPrefix:svc.origin] && (url.length == n || [@"/?#" containsString:[url substringWithRange:NSMakeRange(n, 1)]])) return svc;
    }
    return nil;
}

static void carrierServiceReady(CarrierService *svc) {
    if (svc.ready) return;
    svc.ready = YES;
    fprintf(stderr, "carrier: %s answers\n", svc.origin.UTF8String);
    for (NSArray *wait in svc.waiting) [(WKWebView *)wait[0] loadRequest:[NSURLRequest requestWithURL:[NSURL URLWithString:wait[1]]]];
    [svc.waiting removeAllObjects];
}

static void carrierStartService(CarrierService *svc) {
    if (svc.task.running) return;
    NSFileManager *files = NSFileManager.defaultManager;
    [files createDirectoryAtPath:svc.data withIntermediateDirectories:YES attributes:nil error:nil];
    for (NSString *folder in svc.folders) [files createDirectoryAtPath:folder withIntermediateDirectories:YES attributes:nil error:nil];
    if (![files fileExistsAtPath:svc.log]) [files createFileAtPath:svc.log contents:nil attributes:nil];
    NSTask *task = [NSTask new];
    task.executableURL = [NSURL fileURLWithPath:svc.program];
    task.arguments = svc.args;
    task.currentDirectoryURL = [NSURL fileURLWithPath:svc.data];
    NSMutableDictionary *env = [NSProcessInfo.processInfo.environment mutableCopy];
    [env addEntriesFromDictionary:svc.env];
    task.environment = env;
    NSPipe *output = [NSPipe pipe];
    task.standardOutput = output;
    NSFileHandle *log = [NSFileHandle fileHandleForWritingAtPath:svc.log];
    [log seekToEndOfFile];
    task.standardError = log ?: NSFileHandle.fileHandleWithNullDevice;
    task.standardInput = NSFileHandle.fileHandleWithNullDevice;
    __block BOOL told = NO;
    output.fileHandleForReading.readabilityHandler = ^(NSFileHandle *handle) {
        NSData *chunk = handle.availableData;
        if (!chunk.length) { handle.readabilityHandler = nil; return; }
        if (!told && memchr(chunk.bytes, '\n', chunk.length)) {
            told = YES;
            dispatch_async(dispatch_get_main_queue(), ^{ carrierServiceReady(svc); });
        }
    };
    task.terminationHandler = ^(NSTask *ended) {
        dispatch_async(dispatch_get_main_queue(), ^{
            fprintf(stderr, "carrier: %s ended (%d)\n", svc.origin.UTF8String, ended.terminationStatus);
            svc.ready = NO;
            // A view still waiting loads anyway and shows why (e.g. an offline/away page).
            carrierServiceReady(svc);
            svc.ready = NO;
        });
    };
    NSError *error;
    svc.ready = NO;
    if (![task launchAndReturnError:&error]) {
        fprintf(stderr, "carrier: could not start %s for %s: %s\n", svc.program.UTF8String, svc.origin.UTF8String,
            error.localizedDescription.UTF8String);
        carrierServiceReady(svc);
        return;
    }
    svc.task = task;
    fprintf(stderr, "carrier: starting %s\n", svc.origin.UTF8String);
}

// Loads url in view, first starting the app that answers it (if it is a declared service that is not up).
static void carrierLoadURL(WKWebView *view, NSString *url) {
    CarrierService *svc = url ? carrierServiceFor(url) : nil;
    if (svc && !(svc.ready && svc.task.running)) {
        [svc.waiting addObject:@[view, url]];
        carrierStartService(svc);
        return;
    }
    [view loadRequest:[NSURLRequest requestWithURL:[NSURL URLWithString:url]]];
}

@implementation Carrier

// A frame is { top, height }: with a height the view is docked at that distance from the top; without one it fills the
// window below top. The shell measures from the top; AppKit from the bottom.
- (NSRect)frameFrom:(JSValue *)frame inWindow:(NSWindow *)window {
    NSRect bounds = window.contentView.bounds;
    double top = (!frame || frame[@"top"].isUndefined) ? 0 : frame[@"top"].toDouble;
    double h = (!frame || frame[@"height"].isUndefined) ? bounds.size.height - top : frame[@"height"].toDouble;
    return NSMakeRect(0, bounds.size.height - top - h, bounds.size.width, h);
}
- (NSAutoresizingMaskOptions)maskFor:(JSValue *)frame {
    BOOL docked = frame && !frame[@"height"].isUndefined;
    return docked ? (NSViewWidthSizable | NSViewMinYMargin) : (NSViewWidthSizable | NSViewHeightSizable);
}

- (BOOL)presentAppInWindow:(NSNumber *)windowId enabled:(BOOL)enabled {
    NSWindow *window = self.windows[windowId];
    if (!window) return NO;
    NSButton *button = self.presentationButtons[windowId];
    if (enabled) {
        if (button) return YES;
        if ([self.fullScreenTransitions containsObject:windowId]) return NO;
        button = [NSButton buttonWithTitle:@"Exit full screen" target:self action:@selector(exitAppFullScreen:)];
        button.identifier = @"exit-app-full-screen";
        button.toolTip = @"Return to tabs (⌃⌘F)";
        [button sizeToFit];
        NSRect frame = button.frame;
        NSRect bounds = window.contentView.bounds;
        frame.origin = NSMakePoint(NSMaxX(bounds) - NSWidth(frame) - 18, NSMaxY(bounds) - NSHeight(frame) - 14);
        button.frame = frame;
        button.autoresizingMask = NSViewMinXMargin | NSViewMinYMargin;
        [window.contentView addSubview:button positioned:NSWindowAbove relativeTo:nil];
        self.presentationButtons[windowId] = button;
        if (!(window.styleMask & NSWindowStyleMaskFullScreen)) {
            [self.presentationOwnsFullScreen addObject:windowId];
            [window toggleFullScreen:nil];
        }
    } else {
        [button removeFromSuperview];
        [self.presentationButtons removeObjectForKey:windowId];
        if ([self.presentationOwnsFullScreen containsObject:windowId] &&
            ![self.fullScreenTransitions containsObject:windowId] && (window.styleMask & NSWindowStyleMaskFullScreen)) {
            [window toggleFullScreen:nil];
        }
    }
    return YES;
}

- (void)exitAppFullScreen:(id)sender {
    JSValue *handler = self.context[@"carrierCommand"];
    if (!handler.isUndefined) [handler callWithArguments:@[@"exitAppFullScreen"]];
}

- (void)windowWillEnterFullScreen:(NSNotification *)notification {
    NSNumber *windowId = [self.windows allKeysForObject:notification.object].firstObject;
    if (windowId) [self.fullScreenTransitions addObject:windowId];
}

- (void)windowDidEnterFullScreen:(NSNotification *)notification {
    NSNumber *windowId = [self.windows allKeysForObject:notification.object].firstObject;
    if (!windowId) return;
    [self.fullScreenTransitions removeObject:windowId];
    if ([self.presentationOwnsFullScreen containsObject:windowId] && !self.presentationButtons[windowId]) {
        dispatch_async(dispatch_get_main_queue(), ^{
            if (!self.presentationButtons[windowId]) [self presentAppInWindow:windowId enabled:NO];
        });
    }
}

- (void)windowWillExitFullScreen:(NSNotification *)notification {
    [self windowWillEnterFullScreen:notification];
}

- (void)endAppPresentationForWindow:(NSWindow *)window {
    NSNumber *windowId = [self.windows allKeysForObject:window].firstObject;
    if (!windowId) return;
    [self.fullScreenTransitions removeObject:windowId];
    [self.presentationOwnsFullScreen removeObject:windowId];
    if (!self.presentationButtons[windowId]) return;
    [self presentAppInWindow:windowId enabled:NO];
    JSValue *handler = self.context[@"carrierCommand"];
    if (!handler.isUndefined) [handler callWithArguments:@[@"exitAppFullScreen"]];
}

- (void)windowDidExitFullScreen:(NSNotification *)notification {
    [self endAppPresentationForWindow:notification.object];
}

- (void)windowDidFailToEnterFullScreen:(NSWindow *)window {
    [self endAppPresentationForWindow:window];
}

- (void)windowDidFailToExitFullScreen:(NSWindow *)window {
    [self endAppPresentationForWindow:window];
}

- (void)install {
    __weak Carrier *weak = self;
    JSContext *js = self.context;
    js.exceptionHandler = ^(JSContext *context, JSValue *exception) {
        fprintf(stderr, "carrier: %s\n%s\n", exception.toString.UTF8String, [exception[@"stack"] toString].UTF8String);
    };
    js[@"carrierLog"] = ^(NSString *text) { fprintf(stdout, "%s\n", text.UTF8String); fflush(stdout); };
    js[@"carrierQuit"] = ^(int code) { exit(code); };
    const char *environment = getenv("CARRIER_ENV");
    NSString *declared = environment ? @(environment) : nil;
    // Opened from Finder nothing sets CARRIER_ENV: an app that carries its own pages says where they are in
    // Resources/carrier-env.json, with {here} for its Resources folder (as carrier-env.json beside carrier.exe does).
    if (!declared) {
        NSString *resources = NSBundle.mainBundle.resourcePath;
        NSString *text = [NSString stringWithContentsOfFile:[resources stringByAppendingPathComponent:@"carrier-env.json"]
            encoding:NSUTF8StringEncoding error:nil];
        if (text) declared = [text stringByReplacingOccurrencesOfString:@"{here}" withString:resources];
    }
    js[@"carrierEnv"] = declared ?: @"{}";
    NSDictionary *parsedEnv = declared ? [NSJSONSerialization JSONObjectWithData:[declared dataUsingEncoding:NSUTF8StringEncoding] options:0 error:nil] : nil;
    if ([parsedEnv isKindOfClass:NSDictionary.class] && [parsedEnv[@"services"] isKindOfClass:NSString.class]) carrierReadServices(parsedEnv[@"services"]);
    js[@"carrierHome"] = NSHomeDirectory();
    // A file's bytes, handed to JavaScript without a copy (the shell decides which files a page may have).
    js[@"carrierRead"] = ^JSValue *(NSString *path) {
        JSContext *context = [JSContext currentContext];
        NSData *data = [NSData dataWithContentsOfFile:path options:NSDataReadingMappedIfSafe error:nil];
        if (!data) return [JSValue valueWithUndefinedInContext:context];
        if (!data.length) return [JSValue valueWithJSValueRef:JSObjectMakeTypedArray(context.JSGlobalContextRef,
            kJSTypedArrayTypeUint8Array, 0, NULL) inContext:context];
        JSObjectRef array = JSObjectMakeTypedArrayWithBytesNoCopy(context.JSGlobalContextRef, kJSTypedArrayTypeUint8Array,
            (void *)data.bytes, data.length, releaseData, (__bridge_retained void *)data, NULL);
        return [JSValue valueWithJSValueRef:array inContext:context];
    };
    js[@"carrierWindow"] = ^NSNumber *(JSValue *options) {
        Carrier *carrier = weak;
        double width = options[@"width"].isUndefined ? 1200 : options[@"width"].toDouble;
        double height = options[@"height"].isUndefined ? 800 : options[@"height"].toDouble;
        NSWindow *window = [[NSWindow alloc] initWithContentRect:NSMakeRect(120, 120, width, height)
            styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable | NSWindowStyleMaskResizable |
                NSWindowStyleMaskMiniaturizable | NSWindowStyleMaskFullSizeContentView
            backing:NSBackingStoreBuffered defer:NO];
        // The strip sits under the traffic lights.
        window.titlebarAppearsTransparent = YES;
        window.titleVisibility = NSWindowTitleHidden;
        window.releasedWhenClosed = NO;
        window.delegate = carrier;
        window.collectionBehavior |= NSWindowCollectionBehaviorFullScreenPrimary;
        window.title = options[@"title"].isUndefined ? @"Carrier" : options[@"title"].toString;
        [window makeKeyAndOrderFront:nil];
        NSNumber *id = @(++carrier.next);
        carrier.windows[id] = window;
        return id;
    };
    js[@"carrierView"] = ^NSNumber *(NSNumber *windowId, NSString *url, JSValue *frame, JSValue *options) {
        Carrier *carrier = weak;
        NSWindow *window = carrier.windows[windowId];
        if (!window) return nil;
        WKWebViewConfiguration *configuration = [WKWebViewConfiguration new];
        [configuration setURLSchemeHandler:carrier forURLScheme:@"carrier"];
        // Every page gets WebGPU (navigator.gpu) where the system's WebKit has it.
        if ([WKPreferences respondsToSelector:@selector(_features)] &&
            [configuration.preferences respondsToSelector:@selector(_setEnabled:forFeature:)])
            for (id feature in [WKPreferences _features])
                if ([[feature valueForKey:@"key"] isEqualToString:@"WebGPUEnabled"])
                    [configuration.preferences _setEnabled:YES forFeature:feature];
        [configuration.userContentController addScriptMessageHandler:carrier name:@"carrier"];
        NSNumber *id = @(++carrier.next);
        // Each page learns its view id, so the shell can tell pages apart.
        // The page's side of the contract: window.carrier.post(message) and 'carrier' events. Pages never name WebKit.
        NSString *script = [NSString stringWithFormat:@"window.carrierView=%@;window.carrier=Object.freeze({view:%@,"
            "post:message=>window.webkit.messageHandlers.carrier.postMessage(String(message))});", id, id];
        // A page may be given a script of the shell's at document start (pages get their bridge this way).
        if (options.isObject && [options[@"script"] isString]) script = [script stringByAppendingString:options[@"script"].toString];
        [configuration.userContentController addUserScript:[[WKUserScript alloc] initWithSource:script
            injectionTime:WKUserScriptInjectionTimeAtDocumentStart forMainFrameOnly:YES]];
        WKWebView *view = [[WKWebView alloc] initWithFrame:[carrier frameFrom:frame inWindow:window] configuration:configuration];
        view.autoresizingMask = [carrier maskFor:frame];
        view.navigationDelegate = carrier;
        view.UIDelegate = carrier;
        [view addObserver:carrier forKeyPath:@"title" options:0 context:NULL];
        [view addObserver:carrier forKeyPath:@"URL" options:0 context:NULL];
        // The page's colour (its theme-color, over its background) for the toolbar: carrierColored(viewId, rgb).
        [view addObserver:carrier forKeyPath:@"themeColor" options:NSKeyValueObservingOptionInitial context:NULL];
        [view addObserver:carrier forKeyPath:@"underPageBackgroundColor" options:NSKeyValueObservingOptionInitial context:NULL];
        if (@available(macOS 13.3, *)) view.inspectable = YES;
        [window.contentView addSubview:view];
        carrier.views[id] = view;
        NSURL *address = [NSURL URLWithString:url];
        // A page on disk reads its own folder (its scripts, styles and pictures), as a browser's file view does.
        if (address.isFileURL) [view loadFileURL:address allowingReadAccessToURL:address.URLByDeletingLastPathComponent];
        else carrierLoadURL(view, url);
        return id;
    };
    // A native slot: a library's own view placed in a view. The library exports
    // attach(NSView *parent) (it adds its view over the parent), stop(), and optionally canClose() -> bool.
    js[@"carrierNative"] = ^BOOL(NSNumber *viewId, JSValue *spec) {
        Carrier *carrier = weak;
        WKWebView *view = carrier.views[viewId];
        if (!view || !spec.isObject) return NO;
        NSString *library = spec[@"library"].toString;
        void *handle = dlopen(library.fileSystemRepresentation, RTLD_NOW | RTLD_LOCAL);
        if (!handle) { fprintf(stderr, "carrier: %s\n", dlerror()); return NO; }
        void (*attach)(void *) = dlsym(handle, spec[@"attach"].toString.UTF8String);
        void (*stop)(void) = spec[@"stop"].isString ? dlsym(handle, spec[@"stop"].toString.UTF8String) : NULL;
        bool (*canClose)(void) = spec[@"canClose"].isString ? dlsym(handle, spec[@"canClose"].toString.UTF8String) : NULL;
        if (!attach) { fprintf(stderr, "carrier: %s has no %s\n", library.UTF8String, spec[@"attach"].toString.UTF8String); return NO; }
        // A library may place its view inside the page's view or beside it (in the window); the views it adds beside
        // the page are kept with the page, so they come to the front with it and appear in captures.
        NSArray<NSView *> *before = [view.superview.subviews copy];
        attach((__bridge void *)view);
        NSMutableArray<NSView *> *beside = [NSMutableArray array];
        for (NSView *added in view.superview.subviews) if (![before containsObject:added]) [beside addObject:added];
        carrier.natives[viewId] = @[[NSValue valueWithPointer:(void *)stop], [NSValue valueWithPointer:(void *)canClose],
            [NSPointerArray weakObjectsPointerArray]];
        for (NSView *added in beside) [(NSPointerArray *)carrier.natives[viewId][2] addPointer:(__bridge void *)added];
        return YES;
    };
    // Whether a view may close now: its native library may ask the user first (unsaved work).
    js[@"carrierCanClose"] = ^BOOL(NSNumber *viewId) {
        bool (*canClose)(void) = (bool (*)(void))weak.natives[viewId][1].pointerValue;
        return canClose ? canClose() : YES;
    };
    // A file or folder watched by the OS's change events (FSEvents): callback(path) for each change at or under it.
    // Nothing is checked on a clock; the OS says when something changed.
    js[@"carrierWatch"] = ^NSNumber *(NSString *path, JSValue *callback) {
        Carrier *carrier = weak;
        NSString *target = path.stringByStandardizingPath;
        BOOL folder = NO;
        [NSFileManager.defaultManager fileExistsAtPath:target isDirectory:&folder];
        NSString *watched = folder ? target : target.stringByDeletingLastPathComponent;
        NSNumber *id = @(++carrier.next);
        NSArray *box = @[id, target];
        FSEventStreamContext context = { 0, (__bridge_retained void *)box, NULL, (void (*)(const void *))CFRelease, NULL };
        FSEventStreamRef stream = FSEventStreamCreate(NULL, &watchChanged, &context, (__bridge CFArrayRef)@[watched],
            kFSEventStreamEventIdSinceNow, 0.05, kFSEventStreamCreateFlagFileEvents | kFSEventStreamCreateFlagNoDefer |
            kFSEventStreamCreateFlagUseCFTypes);
        if (!stream) return nil;
        FSEventStreamSetDispatchQueue(stream, dispatch_get_main_queue());
        FSEventStreamStart(stream);
        carrier.watches[id] = @[[NSValue valueWithPointer:stream], callback];
        return id;
    };
    js[@"carrierUnwatch"] = ^(NSNumber *id) {
        NSArray *watch = weak.watches[id];
        if (!watch) return;
        FSEventStreamRef stream = [watch[0] pointerValue];
        FSEventStreamStop(stream);
        FSEventStreamInvalidate(stream);
        FSEventStreamRelease(stream);
        [weak.watches removeObjectForKey:id];
    };
    js[@"carrierLoad"] = ^(NSNumber *viewId, NSString *url) {
        WKWebView *view = weak.views[viewId];
        if (view) carrierLoadURL(view, url);
    };
    js[@"carrierFrame"] = ^(NSNumber *viewId, JSValue *frame) {
        WKWebView *view = weak.views[viewId];
        if (!view) return;
        NSRect old = view.frame;
        view.frame = [weak frameFrom:frame inWindow:view.window];
        view.autoresizingMask = [weak maskFor:frame];
        CGFloat heightChange = NSHeight(view.frame) - NSHeight(old);
        for (NSView *beside in (NSPointerArray *)weak.natives[viewId][2]) {
            if (!beside) continue;
            NSRect adjusted = beside.frame;
            if (beside.autoresizingMask & NSViewHeightSizable) adjusted.size.height = MAX(0, adjusted.size.height + heightChange);
            else if (beside.autoresizingMask & NSViewMinYMargin) adjusted.origin.y += heightChange;
            beside.frame = adjusted;
        }
    };
    js[@"carrierGo"] = ^(NSNumber *viewId, NSString *where) {
        WKWebView *view = weak.views[viewId];
        if ([where isEqualToString:@"back"]) [view goBack];
        else if ([where isEqualToString:@"forward"]) [view goForward];
        else if ([where isEqualToString:@"reload"]) [view reload];
        else if ([where isEqualToString:@"reloadFromOrigin"]) [view reloadFromOrigin];
    };
    // The menu bar: [{ title, items: [{ title, key, command } | { role } | '-'] }]. The first menu is the app's.
    // A command item calls the shell's carrierCommand(command); a role is the OS's own action on whatever has focus
    // (undo, redo, cut, copy, paste, selectAll, quit, minimize, hide), so text editing works in every page.
    js[@"carrierMenu"] = ^(JSValue *menus) {
        Carrier *carrier = weak;
        NSDictionary *roles = @{ @"undo": @"undo:", @"redo": @"redo:", @"cut": @"cut:", @"copy": @"copy:",
            @"paste": @"paste:", @"selectAll": @"selectAll:", @"quit": @"terminate:", @"minimize": @"performMiniaturize:",
            @"hide": @"hide:", @"close": @"performClose:" };
        NSDictionary *roleKeys = @{ @"undo": @"Cmd+Z", @"redo": @"Cmd+Shift+Z", @"cut": @"Cmd+X", @"copy": @"Cmd+C",
            @"paste": @"Cmd+V", @"selectAll": @"Cmd+A", @"quit": @"Cmd+Q", @"minimize": @"Cmd+M", @"hide": @"Cmd+H" };
        NSDictionary *roleTitles = @{ @"undo": @"Undo", @"redo": @"Redo", @"cut": @"Cut", @"copy": @"Copy", @"paste": @"Paste",
            @"selectAll": @"Select All", @"quit": @"Quit", @"minimize": @"Minimize", @"hide": @"Hide", @"close": @"Close" };
        NSMenu *bar = [NSMenu new];
        uint32_t count = [menus[@"length"] toUInt32];
        for (uint32_t m = 0; m < count; m++) {
            JSValue *menu = menus[m];
            NSMenuItem *holder = [NSMenuItem new];
            NSMenu *submenu = [[NSMenu alloc] initWithTitle:menu[@"title"].toString];
            uint32_t n = [menu[@"items"][@"length"] toUInt32];
            for (uint32_t i = 0; i < n; i++) {
                JSValue *entry = menu[@"items"][i];
                if (entry.isString) { [submenu addItem:[NSMenuItem separatorItem]]; continue; }
                NSString *role = entry[@"role"].isString ? entry[@"role"].toString : nil;
                NSString *title = entry[@"title"].isString ? entry[@"title"].toString : (role ? roleTitles[role] : @"");
                NSString *key = entry[@"key"].isString ? entry[@"key"].toString : (role ? roleKeys[role] : nil);
                NSMenuItem *item = [[NSMenuItem alloc] initWithTitle:title ?: @"" action:nil keyEquivalent:@""];
                if (role && roles[role]) item.action = NSSelectorFromString(roles[role]);
                else if (entry[@"command"].isString) {
                    item.action = @selector(command:);
                    item.target = carrier;
                    item.representedObject = entry[@"command"].toString;
                }
                // Keys read "Cmd+Shift+R" (CmdOrCtrl is Cmd here): the last part is the key, the rest its modifiers.
                if (key.length) {
                    NSArray<NSString *> *parts = [key componentsSeparatedByString:@"+"];
                    NSEventModifierFlags flags = 0;
                    for (NSUInteger k = 0; k + 1 < parts.count; k++) {
                        NSString *part = parts[k].lowercaseString;
                        if ([part isEqualToString:@"cmd"] || [part isEqualToString:@"cmdorctrl"]) flags |= NSEventModifierFlagCommand;
                        else if ([part isEqualToString:@"shift"]) flags |= NSEventModifierFlagShift;
                        else if ([part isEqualToString:@"alt"] || [part isEqualToString:@"option"]) flags |= NSEventModifierFlagOption;
                        else if ([part isEqualToString:@"ctrl"]) flags |= NSEventModifierFlagControl;
                    }
                    // Named keys: Tab is the tab character, and with Shift the back-tab AppKit reports for it.
                    NSString *last = parts.lastObject.lowercaseString;
                    if ([last isEqualToString:@"tab"]) last = (flags & NSEventModifierFlagShift) ? @"\x19" : @"\t";
                    item.keyEquivalent = last;
                    item.keyEquivalentModifierMask = flags;
                }
                [submenu addItem:item];
            }
            holder.submenu = submenu;
            [bar addItem:holder];
        }
        NSApp.mainMenu = bar;
    };
    js[@"carrierClose"] = ^(NSNumber *viewId) {
        WKWebView *view = weak.views[viewId];
        if (!view) return;
        // A native slot's library is told first, so it can let go of its view and stop its work.
        void (*stop)(void) = (void (*)(void))weak.natives[viewId][0].pointerValue;
        if (stop) stop();
        [weak.natives removeObjectForKey:viewId];
        [view removeObserver:weak forKeyPath:@"title"];
        [view removeObserver:weak forKeyPath:@"URL"];
        [view removeObserver:weak forKeyPath:@"themeColor"];
        [view removeObserver:weak forKeyPath:@"underPageBackgroundColor"];
        [view removeFromSuperview];
        [weak.views removeObjectForKey:viewId];
    };
    js[@"carrierFront"] = ^(NSNumber *viewId) {
        WKWebView *view = weak.views[viewId];
        if (!view) return;
        [view.superview addSubview:view positioned:NSWindowAbove relativeTo:nil];
        for (NSView *beside in (NSPointerArray *)weak.natives[viewId][2])
            if (beside) [view.superview addSubview:beside positioned:NSWindowAbove relativeTo:view];
        [view.window makeFirstResponder:view];
    };
    js[@"carrierMaximize"] = ^(NSNumber *windowId) { [weak.windows[windowId] zoom:nil]; };
    js[@"carrierAppFullScreen"] = ^BOOL(NSNumber *windowId, BOOL enabled) {
        return [weak presentAppInWindow:windowId enabled:enabled];
    };
    // The window as an image, for checking Carrier by use: each visible webview's snapshot drawn at its frame.
    js[@"carrierCapture"] = ^(NSNumber *windowId, NSString *path) {
        NSWindow *window = weak.windows[windowId];
        if (!window) return;
        NSSize size = window.contentView.bounds.size;
        NSMutableArray<WKWebView *> *shown = [NSMutableArray array];
        for (NSView *view in window.contentView.subviews)
            if ([view isKindOfClass:[WKWebView class]] && !view.hidden) [shown addObject:(WKWebView *)view];
        NSMutableDictionary<NSValue *, NSImage *> *pieces = [NSMutableDictionary dictionary];
        dispatch_group_t group = dispatch_group_create();
        for (WKWebView *view in shown) {
            dispatch_group_enter(group);
            [view takeSnapshotWithConfiguration:nil completionHandler:^(NSImage *image, NSError *error) {
                if (image) pieces[[NSValue valueWithRect:view.frame]] = image;
                dispatch_group_leave(group);
            }];
        }
        dispatch_group_notify(group, dispatch_get_main_queue(), ^{
            NSImage *whole = [[NSImage alloc] initWithSize:size];
            [whole lockFocus];
            [[NSColor windowBackgroundColor] setFill];
            NSRectFill(NSMakeRect(0, 0, size.width, size.height));
            for (NSValue *frame in pieces) [pieces[frame] drawInRect:frame.rectValue];
            // Native views placed in a view (native slots) are drawn over their page, as they appear.
            NSMutableArray<NSView *> *natives = [NSMutableArray array];
            for (WKWebView *view in shown) {
                [natives addObjectsFromArray:view.subviews];
                for (NSNumber *id in weak.views) if (weak.views[id] == view)
                    for (NSView *beside in (NSPointerArray *)weak.natives[id][2]) if (beside) [natives addObject:beside];
            }
            for (NSView *native in natives) {
                if (native.hidden || [NSStringFromClass(native.class) hasPrefix:@"WK"]) continue;
                NSBitmapImageRep *rep = [native bitmapImageRepForCachingDisplayInRect:native.bounds];
                if (!rep) continue;
                [native cacheDisplayInRect:native.bounds toBitmapImageRep:rep];
                NSRect at = [native convertRect:native.bounds toView:window.contentView];
                [rep drawInRect:at];
            }
            [whole unlockFocus];
            NSBitmapImageRep *bitmap = [[NSBitmapImageRep alloc] initWithData:whole.TIFFRepresentation];
            [[bitmap representationUsingType:NSBitmapImageFileTypePNG properties:@{}] writeToFile:path atomically:YES];
        });
    };
    js[@"carrierReadText"] = ^NSString *(NSString *path) {
        return [NSString stringWithContentsOfFile:path encoding:NSUTF8StringEncoding error:nil];
    };
    js[@"carrierShow"] = ^(NSNumber *viewId, BOOL shown) {
        WKWebView *view = weak.views[viewId];
        if (!view || view.hidden == !shown) return;
        view.hidden = !shown;
        for (NSView *beside in (NSPointerArray *)weak.natives[viewId][2]) {
            if (!beside) continue;
            if (shown) {
                beside.hidden = [[weak.nativeVisibility objectForKey:beside] boolValue];
                [weak.nativeVisibility removeObjectForKey:beside];
            } else {
                [weak.nativeVisibility setObject:@(beside.hidden) forKey:beside];
                beside.hidden = YES;
            }
        }
    };
    js[@"carrierSend"] = ^(NSNumber *viewId, NSString *message) {
        WKWebView *view = weak.views[viewId];
        if (!view) return;
        NSData *json = [NSJSONSerialization dataWithJSONObject:@[message] options:0 error:nil];
        NSString *argument = [[NSString alloc] initWithData:json encoding:NSUTF8StringEncoding];
        [view evaluateJavaScript:[NSString stringWithFormat:
            @"window.dispatchEvent(new MessageEvent('carrier',{data:%@[0]}))", argument] completionHandler:nil];
    };
}

// carrier:// requests: answered by the shell's carrierRequest, in this process.
- (void)webView:(WKWebView *)webView startURLSchemeTask:(id<WKURLSchemeTask>)task {
    NSURLRequest *request = task.request;
    NSNumber *viewId = [self.views allKeysForObject:webView].firstObject ?: @0;
    NSData *body = request.HTTPBody;
    JSValue *bodyValue = body.length ? [JSValue valueWithObject:[[NSString alloc] initWithData:body encoding:NSUTF8StringEncoding]
        inContext:self.context] : [JSValue valueWithUndefinedInContext:self.context];
    JSValue *input = [JSValue valueWithObject:@{ @"view": viewId, @"method": request.HTTPMethod ?: @"GET",
        @"url": request.URL.absoluteString, @"headers": request.allHTTPHeaderFields ?: @{} } inContext:self.context];
    input[@"body"] = bodyValue;
    [self.live setObject:@1 forKey:task];
    __weak Carrier *weak = self;
    void (^answer)(JSValue *) = ^(JSValue *result) {
        if (![weak.live objectForKey:task]) return;
        [weak.live removeObjectForKey:task];
        NSInteger status = result[@"status"].isUndefined ? 200 : result[@"status"].toInt32;
        NSMutableDictionary *headers = [NSMutableDictionary dictionary];
        JSValue *given = result[@"headers"];
        if (given.isObject) for (NSString *key in [given toDictionary]) headers[key] = [given[key] toString];
        NSHTTPURLResponse *response = [[NSHTTPURLResponse alloc] initWithURL:request.URL statusCode:status
            HTTPVersion:@"HTTP/1.1" headerFields:headers];
        [task didReceiveResponse:response];
        [task didReceiveData:bodyData(result[@"body"])];
        [task didFinish];
    };
    JSValue *handler = self.context[@"carrierRequest"];
    JSValue *result = [handler callWithArguments:@[input]];
    if (result.isObject && [result hasProperty:@"then"] && [result[@"then"] isObject]) {
        JSValue *fail = [JSValue valueWithObject:^(JSValue *error) {
            JSValue *failure = [JSValue valueWithObject:@{ @"status": @500, @"body": error.toString ?: @"Error" } inContext:weak.context];
            answer(failure);
        } inContext:self.context];
        [result invokeMethod:@"then" withArguments:@[[JSValue valueWithObject:answer inContext:self.context], fail]];
    } else answer(result ?: [JSValue valueWithObject:@{ @"status": @500 } inContext:self.context]);
}

- (void)webView:(WKWebView *)webView stopURLSchemeTask:(id<WKURLSchemeTask>)task { [self.live removeObjectForKey:task]; }

// A page's colour as one 24-bit RGB: its theme colour composited over its background, in the view's own appearance
// (light or dark) from page luminance. Undefined when the page has neither.
- (void)reportColorOf:(WKWebView *)view viewId:(NSNumber *)viewId {
    JSValue *handler = self.context[@"carrierColored"];
    if (handler.isUndefined) return;
    __block NSNumber *rgb = nil;
    [view.effectiveAppearance performAsCurrentDrawingAppearance:^{
        NSColor *base = [view.underPageBackgroundColor colorUsingColorSpace:NSColorSpace.sRGBColorSpace];
        NSColor *theme = [view.themeColor colorUsingColorSpace:NSColorSpace.sRGBColorSpace] ?: base;
        if (!theme) return;
        CGFloat alpha = theme.alphaComponent;
        CGFloat fg[] = {theme.redComponent, theme.greenComponent, theme.blueComponent};
        CGFloat bg[] = {base ? base.redComponent : 1, base ? base.greenComponent : 1, base ? base.blueComponent : 1};
        unsigned value = 0;
        for (int i = 0; i < 3; ++i) {
            CGFloat component = fg[i] * alpha + bg[i] * (1 - alpha);
            value = (value << 8) | (unsigned)lround(255 * fmin(1, fmax(0, component)));
        }
        rgb = @(value);
    }];
    [handler callWithArguments:@[viewId, rgb ?: [JSValue valueWithUndefinedInContext:self.context]]];
}

// Each page's address and title go to the shell as they change: carrierNavigated(viewId, url, title).
- (void)observeValueForKeyPath:(NSString *)keyPath ofObject:(id)object change:(NSDictionary *)change context:(void *)context {
    WKWebView *view = object;
    NSNumber *viewId = [self.views allKeysForObject:view].firstObject;
    if ([keyPath isEqualToString:@"themeColor"] || [keyPath isEqualToString:@"underPageBackgroundColor"]) {
        if (viewId) [self reportColorOf:view viewId:viewId];
        return;
    }
    JSValue *handler = self.context[@"carrierNavigated"];
    if (viewId && !handler.isUndefined)
        [handler callWithArguments:@[viewId, view.URL.absoluteString ?: @"", view.title ?: @""]];
}

// A view's own page that did not load: carrierFailed(viewId, url, status, reason). Its server answered 400 or more, or
// nothing answered (unreachable; insecure for a certificate fault; failed). A load the page cancelled is not one.
- (void)reportFailedView:(WKWebView *)view url:(NSString *)url status:(NSInteger)status reason:(NSString *)reason {
    NSNumber *viewId = [self.views allKeysForObject:view].firstObject;
    JSValue *handler = self.context[@"carrierFailed"];
    if (viewId && !handler.isUndefined) [handler callWithArguments:@[viewId, url ?: @"", @(status), reason]];
}
- (void)webView:(WKWebView *)webView didFailProvisionalNavigation:(WKNavigation *)navigation withError:(NSError *)error {
    if ([error.domain isEqualToString:NSURLErrorDomain] && error.code == NSURLErrorCancelled) return;
    if ([error.domain isEqualToString:@"WebKitErrorDomain"] && error.code == 102) return;   // the load was replaced by another
    NSString *reason = @"failed";
    if ([error.domain isEqualToString:NSURLErrorDomain]) {
        if (error.code <= NSURLErrorSecureConnectionFailed && error.code >= NSURLErrorClientCertificateRequired) reason = @"insecure";
        else if (error.code == NSURLErrorTimedOut || error.code == NSURLErrorCannotFindHost || error.code == NSURLErrorCannotConnectToHost ||
                 error.code == NSURLErrorNetworkConnectionLost || error.code == NSURLErrorDNSLookupFailed || error.code == NSURLErrorNotConnectedToInternet)
            reason = @"unreachable";
    }
    NSString *url = [error.userInfo[NSURLErrorFailingURLErrorKey] absoluteString] ?: error.userInfo[NSURLErrorFailingURLStringErrorKey];
    [self reportFailedView:webView url:url status:0 reason:reason];
}
- (void)webView:(WKWebView *)webView decidePolicyForNavigationResponse:(WKNavigationResponse *)response
                                                       decisionHandler:(void (^)(WKNavigationResponsePolicy))decisionHandler {
    // A file the page asks to have saved (Content-Disposition: attachment) or one WebKit cannot show (a disk image) is
    // downloaded into ~/Downloads, never drawn as text (e.g. .dmg archives).
    NSString *disposition = [response.response isKindOfClass:NSHTTPURLResponse.class]
        ? [((NSHTTPURLResponse *)response.response) valueForHTTPHeaderField:@"Content-Disposition"] : nil;
    if (response.forMainFrame && (!response.canShowMIMEType || [disposition.lowercaseString hasPrefix:@"attachment"])) {
        decisionHandler(WKNavigationResponsePolicyDownload);
        return;
    }
    decisionHandler(WKNavigationResponsePolicyAllow);
    if (!response.forMainFrame || ![response.response isKindOfClass:NSHTTPURLResponse.class]) return;
    NSInteger status = ((NSHTTPURLResponse *)response.response).statusCode;
    if (status >= 400) [self reportFailedView:webView url:response.response.URL.absoluteString status:status reason:@"answered"];
}

- (void)webView:(WKWebView *)webView navigationResponse:(WKNavigationResponse *)response didBecomeDownload:(WKDownload *)download {
    download.delegate = self;
}
- (void)webView:(WKWebView *)webView navigationAction:(WKNavigationAction *)action didBecomeDownload:(WKDownload *)download {
    download.delegate = self;
}
// Saved under its own name in ~/Downloads ("name 2.ext" when that is taken), then shown in Finder.
- (void)download:(WKDownload *)download decideDestinationUsingResponse:(NSURLResponse *)response
    suggestedFilename:(NSString *)name completionHandler:(void (^)(NSURL *))completionHandler {
    NSString *folder = [NSHomeDirectory() stringByAppendingPathComponent:@"Downloads"];
    NSString *base = name.lastPathComponent.length ? name.lastPathComponent : @"download";
    NSString *path = [folder stringByAppendingPathComponent:base];
    for (int n = 2; [NSFileManager.defaultManager fileExistsAtPath:path]; n++) {
        NSString *stem = base.stringByDeletingPathExtension, *ext = base.pathExtension;
        path = [folder stringByAppendingPathComponent:ext.length ? [NSString stringWithFormat:@"%@ %d.%@", stem, n, ext]
            : [NSString stringWithFormat:@"%@ %d", stem, n]];
    }
    [self.downloads setObject:path forKey:download];
    completionHandler([NSURL fileURLWithPath:path]);
}
- (void)downloadDidFinish:(WKDownload *)download {
    NSString *path = [self.downloads objectForKey:download];
    if (path) [NSWorkspace.sharedWorkspace activateFileViewerSelectingURLs:@[[NSURL fileURLWithPath:path]]];
    [self.downloads removeObjectForKey:download];
}
- (void)download:(WKDownload *)download didFailWithError:(NSError *)error resumeData:(NSData *)resumeData {
    fprintf(stderr, "carrier: download failed: %s\n", error.localizedDescription.UTF8String);
    [self.downloads removeObjectForKey:download];
}

- (void)userContentController:(WKUserContentController *)controller didReceiveScriptMessage:(WKScriptMessage *)message {
    NSNumber *viewId = [self.views allKeysForObject:message.webView].firstObject ?: @0;
    JSValue *handler = self.context[@"carrierMessage"];
    if (!handler.isUndefined) [handler callWithArguments:@[viewId, message.body ?: [NSNull null]]];
}

- (void)command:(NSMenuItem *)item {
    JSValue *handler = self.context[@"carrierCommand"];
    if (!handler.isUndefined) [handler callWithArguments:@[item.representedObject ?: @""]];
}

// A menu item whose key is Tab never fires by itself: AppKit takes Control-Tab for moving the keyboard focus, and a web
// page takes Tab, before the menu is asked. So Tab with a modifier is matched here, as it arrives, against the menu's
// own items, and the item's command runs (e.g. Shift-Tab and Control-Shift-Tab move between tabs). Plain Tab is
// never taken.
static NSMenuItem *tabItem(NSMenu *menu, NSEventModifierFlags flags) {
    for (NSMenuItem *item in menu.itemArray) {
        if (item.submenu) { NSMenuItem *found = tabItem(item.submenu, flags); if (found) return found; continue; }
        BOOL tab = [item.keyEquivalent isEqualToString:@"\t"] || [item.keyEquivalent isEqualToString:@"\x19"];
        if (tab && item.isEnabled && (item.keyEquivalentModifierMask & NSEventModifierFlagDeviceIndependentFlagsMask) == flags) return item;
    }
    return nil;
}

- (void)applicationDidFinishLaunching:(NSNotification *)notification {
    [NSEvent addLocalMonitorForEventsMatchingMask:NSEventMaskKeyDown handler:^NSEvent *(NSEvent *event) {
        NSEventModifierFlags flags = event.modifierFlags & (NSEventModifierFlagCommand | NSEventModifierFlagShift |
            NSEventModifierFlagOption | NSEventModifierFlagControl);
        if (event.keyCode != 48 || !flags) return event;   // plain Tab always goes to the page
        NSMenuItem *item = tabItem(NSApp.mainMenu, flags);
        fprintf(stderr, "carrier: Tab with modifiers %#lx: %s\n", (unsigned long)flags, item ? item.title.UTF8String : "no menu item");
        if (!item || !item.action) return event;
        [NSApp sendAction:item.action to:item.target from:item];
        return nil;
    }];
    self.windows = [NSMutableDictionary dictionary];
    self.views = [NSMutableDictionary dictionary];
    self.natives = [NSMutableDictionary dictionary];
    self.nativeVisibility = [NSMapTable weakToStrongObjectsMapTable];
    self.presentationButtons = [NSMutableDictionary dictionary];
    self.presentationOwnsFullScreen = [NSMutableSet set];
    self.fullScreenTransitions = [NSMutableSet set];
    self.watches = [NSMutableDictionary dictionary];
    self.downloads = [NSMapTable strongToStrongObjectsMapTable];
    current = self;
    self.live = [NSMapTable strongToStrongObjectsMapTable];
    self.context = [JSContext new];
    [self install];
    NSError *error;
    NSString *source = [NSString stringWithContentsOfFile:self.entry encoding:NSUTF8StringEncoding error:&error];
    if (!source) { fprintf(stderr, "carrier: %s\n", error.localizedDescription.UTF8String); exit(1); }
    [self.context evaluateScript:source withSourceURL:[NSURL fileURLWithPath:self.entry]];
    JSValue *opened = self.context[@"carrierOpenURL"];
    if (!opened.isUndefined) for (NSString *url in self.pendingURLs) [opened callWithArguments:@[url]];
    self.pendingURLs = nil;
    [NSApp activateIgnoringOtherApps:YES];
    // SIGUSR1 asks the shell for carrierSignal(): a way to reach a running Carrier from outside, for checks.
    signal(SIGUSR1, SIG_IGN);
    static dispatch_source_t usr1;
    usr1 = dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, SIGUSR1, 0, dispatch_get_main_queue());
    __weak Carrier *weak = self;
    dispatch_source_set_event_handler(usr1, ^{
        JSValue *handler = weak.context[@"carrierSignal"];
        if (!handler.isUndefined) [handler callWithArguments:@[]];
    });
    dispatch_resume(usr1);
}

- (BOOL)applicationShouldTerminateAfterLastWindowClosed:(NSApplication *)sender { return YES; }

- (void)applicationWillTerminate:(NSNotification *)notification {
    for (CarrierService *svc in carrierServices) if (svc.task.running) [svc.task terminate];
}

// Quitting asks the shell first (carrierQuitting): a native slot may have unsaved work to ask about.
- (NSApplicationTerminateReply)applicationShouldTerminate:(NSApplication *)sender {
    JSValue *handler = self.context[@"carrierQuitting"];
    if (handler.isUndefined) return NSTerminateNow;
    return [[handler callWithArguments:@[]] toBool] ? NSTerminateNow : NSTerminateCancel;
}

// Links from other apps: carrierOpenURL(url) for each, once the shell is running.
- (void)application:(NSApplication *)application openURLs:(NSArray<NSURL *> *)urls {
    for (NSURL *url in urls) {
        if (!self.context) { [self.pendingURLs ?: (self.pendingURLs = [NSMutableArray array]) addObject:url.absoluteString]; continue; }
        JSValue *handler = self.context[@"carrierOpenURL"];
        if (!handler.isUndefined) [handler callWithArguments:@[url.absoluteString]];
    }
}

// ---- The page's own windows: dialogs, file pickers, and windows it opens ----

- (NSWindow *)sheetWindowFor:(WKWebView *)view { return view.window ?: NSApp.mainWindow; }

- (void)webView:(WKWebView *)webView runJavaScriptAlertPanelWithMessage:(NSString *)message
    initiatedByFrame:(WKFrameInfo *)frame completionHandler:(void (^)(void))completionHandler {
    NSAlert *alert = [NSAlert new];
    alert.messageText = frame.request.URL.host ?: @"";
    alert.informativeText = message;
    [alert addButtonWithTitle:@"OK"];
    [alert beginSheetModalForWindow:[self sheetWindowFor:webView] completionHandler:^(NSModalResponse r) { completionHandler(); }];
}

- (void)webView:(WKWebView *)webView runJavaScriptConfirmPanelWithMessage:(NSString *)message
    initiatedByFrame:(WKFrameInfo *)frame completionHandler:(void (^)(BOOL))completionHandler {
    NSAlert *alert = [NSAlert new];
    alert.messageText = frame.request.URL.host ?: @"";
    alert.informativeText = message;
    [alert addButtonWithTitle:@"OK"];
    [alert addButtonWithTitle:@"Cancel"];
    [alert beginSheetModalForWindow:[self sheetWindowFor:webView] completionHandler:^(NSModalResponse r) {
        completionHandler(r == NSAlertFirstButtonReturn);
    }];
}

- (void)webView:(WKWebView *)webView runJavaScriptTextInputPanelWithPrompt:(NSString *)prompt defaultText:(NSString *)text
    initiatedByFrame:(WKFrameInfo *)frame completionHandler:(void (^)(NSString *))completionHandler {
    NSAlert *alert = [NSAlert new];
    alert.messageText = frame.request.URL.host ?: @"";
    alert.informativeText = prompt;
    NSTextField *field = [[NSTextField alloc] initWithFrame:NSMakeRect(0, 0, 300, 24)];
    field.stringValue = text ?: @"";
    alert.accessoryView = field;
    [alert addButtonWithTitle:@"OK"];
    [alert addButtonWithTitle:@"Cancel"];
    alert.window.initialFirstResponder = field;
    [alert beginSheetModalForWindow:[self sheetWindowFor:webView] completionHandler:^(NSModalResponse r) {
        completionHandler(r == NSAlertFirstButtonReturn ? field.stringValue : nil);
    }];
}

- (void)webView:(WKWebView *)webView runOpenPanelWithParameters:(WKOpenPanelParameters *)parameters
    initiatedByFrame:(WKFrameInfo *)frame completionHandler:(void (^)(NSArray<NSURL *> *))completionHandler {
    NSOpenPanel *panel = [NSOpenPanel openPanel];
    panel.allowsMultipleSelection = parameters.allowsMultipleSelection;
    panel.canChooseDirectories = parameters.allowsDirectories;
    panel.canChooseFiles = YES;
    [panel beginSheetModalForWindow:[self sheetWindowFor:webView] completionHandler:^(NSModalResponse r) {
        completionHandler(r == NSModalResponseOK ? panel.URLs : nil);
    }];
}

// A page opening a window (target=_blank, window.open) gets a tab instead: carrierPopup(viewId, url).
- (WKWebView *)webView:(WKWebView *)webView createWebViewWithConfiguration:(WKWebViewConfiguration *)configuration
    forNavigationAction:(WKNavigationAction *)action windowFeatures:(WKWindowFeatures *)features {
    NSNumber *viewId = [self.views allKeysForObject:webView].firstObject ?: @0;
    JSValue *handler = self.context[@"carrierPopup"];
    NSString *url = action.request.URL.absoluteString;
    if (url.length && !handler.isUndefined) [handler callWithArguments:@[viewId, url]];
    return nil;
}
@end

int main(int argc, const char *argv[]) {
    @autoreleasepool {
        // The shell is the argument, or the shell.js in the app's Resources.
        NSString *entry = argc >= 2 ? @(argv[1]) : [NSBundle.mainBundle pathForResource:@"shell" ofType:@"js"];
        if (!entry) { fprintf(stderr, "Usage: carrier SHELL.js\n"); return 64; }
        NSApplication *app = [NSApplication sharedApplication];
        app.activationPolicy = NSApplicationActivationPolicyRegular;
        Carrier *carrier = [Carrier new];
        carrier.entry = entry;
        app.delegate = carrier;
        [app run];
    }
    return 0;
}
