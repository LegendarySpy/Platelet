// The macOS side of Platelet. AppKit calls run on the main thread. Anything that answers later posts
// an event and writes one byte to a pipe the window already waits on, so an idle app stays asleep.
#import <AppKit/AppKit.h>
#import <CoreServices/CoreServices.h>
#import <CommonCrypto/CommonDigest.h>
#import <Quartz/Quartz.h>
#import <Security/Security.h>
#include <fcntl.h>
#include <sys/attr.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/xattr.h>
#include <unistd.h>

enum {
    EV_COMMAND = 1,
    EV_CONTEXT,
    EV_MAGNIFY,
    EV_DRAG_ENDED,
    EV_CHANGED,
    EV_LOOK,
    EV_PICKED,
    EV_ANSWER,
    EV_SNAPSHOTS,
    EV_CONTAINER,
    EV_MOUNTS,
    EV_LATEST,
    EV_INSTALLED,
};

@interface PlatEvent : NSObject
@property int64_t kind, a, b;
@property double x, y;
@property NSData *text;
@end
@implementation PlatEvent
@end

static NSMutableArray<PlatEvent *> *g_events;
static NSData *g_text;
static int g_pipe[2] = {-1, -1};
static __weak NSWindow *g_window;
static __weak NSView *g_view;
static NSEvent *g_mouse;
static uint64_t g_enabled = ~0ull, g_checked;

static NSString *str(const uint8_t *p, size_t n) {
    return [[NSString alloc] initWithBytes:p length:n encoding:NSUTF8StringEncoding] ?: @"";
}

// File names are bytes, and not always UTF-8, so they never pass through NSString on the way in.
static NSURL *url_of(const uint8_t *p, size_t n) {
    char path[PATH_MAX * 4];
    if (n == 0 || n >= sizeof path) return nil;
    memcpy(path, p, n);
    path[n] = 0;
    struct stat st;
    bool dir = lstat(path, &st) == 0 && S_ISDIR(st.st_mode);
    return [NSURL fileURLWithFileSystemRepresentation:path isDirectory:dir relativeToURL:nil];
}

static NSData *bytes_of(NSURL *url) {
    const char *path = url.fileSystemRepresentation;
    return path ? [NSData dataWithBytes:path length:strlen(path)] : nil;
}

static void put(NSMutableData *out, NSString *field) {
    NSData *d = [field ?: @"" dataUsingEncoding:NSUTF8StringEncoding];
    [out appendData:d];
    [out appendBytes:"" length:1];
}

static void post_event(int64_t kind, int64_t a, int64_t b, double x, double y, NSData *text) {
    PlatEvent *e = [PlatEvent new];
    e.kind = kind; e.a = a; e.b = b; e.x = x; e.y = y; e.text = text;
    @synchronized(g_events) { [g_events addObject:e]; }
    (void)write(g_pipe[1], "", 1);
}

int64_t plat_open_pipe(uint64_t *writer) {
    if (g_pipe[0] < 0) {
        g_events = [NSMutableArray new];
        if (pipe(g_pipe) != 0) return -1;
        for (int i = 0; i < 2; i++) {
            fcntl(g_pipe[i], F_SETFL, O_NONBLOCK);
            fcntl(g_pipe[i], F_SETFD, FD_CLOEXEC);
        }
    }
    *writer = (uint64_t)g_pipe[1];
    return g_pipe[0];
}

void plat_drain(void) {
    char sink[256];
    while (read(g_pipe[0], sink, sizeof sink) > 0) {}
}

// The next waiting event's kind, or 0. Its text stays readable through plat_text.
int64_t plat_next(int64_t *nums, size_t n) {
    PlatEvent *e;
    @synchronized(g_events) {
        e = g_events.firstObject;
        if (e) [g_events removeObjectAtIndex:0];
    }
    if (!e || n < 5) return 0;
    g_text = e.text;
    nums[0] = (int64_t)g_text.length;
    nums[1] = e.a;
    nums[2] = e.b;
    nums[3] = (int64_t)(e.x * 1000);
    nums[4] = (int64_t)(e.y * 1000);
    return e.kind;
}

void plat_text(uint8_t *out, size_t cap) { [g_text getBytes:out length:cap]; }

static size_t answer(NSData *text) {
    g_text = text;
    return text.length;
}

#pragma mark - Menus

@interface PlatTarget : NSResponder <NSMenuItemValidation, QLPreviewPanelDataSource, QLPreviewPanelDelegate, NSDraggingSource, NSMenuDelegate>
@property NSInteger chosen;
@property NSURL *preview, *open_with;
@property NSRect preview_from;
@property bool may_trash;
@end
static PlatTarget *g_target;

@implementation PlatTarget
// The toolkit answers a quit from the system with "canceled" and leaves a moment later, which would
// stop a logout. This leaves the same way without that answer.
- (void)quit:(NSAppleEventDescriptor *)event reply:(NSAppleEventDescriptor *)reply {
    (void)event; (void)reply;
    [NSApp.delegate applicationShouldTerminate:NSApp];
}
- (void)command:(NSMenuItem *)item { post_event(EV_COMMAND, item.tag, 0, 0, 0, nil); }
- (void)pick:(NSMenuItem *)item { self.chosen = item.tag; }
- (void)openWith:(NSMenuItem *)item {
    [NSWorkspace.sharedWorkspace openURLs:@[self.open_with] withApplicationAtURL:item.representedObject
                            configuration:[NSWorkspaceOpenConfiguration configuration] completionHandler:nil];
}
- (BOOL)validateMenuItem:(NSMenuItem *)item {
    if (item.action != @selector(command:)) return YES;
    if (item.representedObject && NSApp.currentEvent.type == NSEventTypeKeyDown) return NO;
    item.state = (g_checked >> item.tag) & 1 ? NSControlStateValueOn : NSControlStateValueOff;
    return (g_enabled >> item.tag) & 1;
}

// Asking which apps open a file is slow enough to feel, so it waits until the submenu opens.
- (void)menuNeedsUpdate:(NSMenu *)menu {
    if (menu.numberOfItems || !self.open_with) return;
    NSWorkspace *ws = NSWorkspace.sharedWorkspace;
    NSURL *usual = [ws URLForApplicationToOpenURL:self.open_with];
    NSMutableArray *apps = [[ws URLsForApplicationsToOpenURL:self.open_with] mutableCopy];
    [apps sortUsingComparator:^(NSURL *a, NSURL *b) {
        return [a.lastPathComponent localizedStandardCompare:b.lastPathComponent];
    }];
    if (usual) { [apps removeObject:usual]; [apps insertObject:usual atIndex:0]; }
    for (NSURL *app in apps) {
        NSString *name = [NSFileManager.defaultManager displayNameAtPath:app.path];
        if ([name.pathExtension isEqual:@"app"]) name = name.stringByDeletingPathExtension;
        if ([app isEqual:usual]) name = [name stringByAppendingString:@" (default)"];
        NSMenuItem *it = [menu addItemWithTitle:name action:@selector(openWith:) keyEquivalent:@""];
        it.target = self;
        it.representedObject = app;
        it.image = [ws iconForFile:app.path];
        it.image.size = NSMakeSize(16, 16);
        if ([app isEqual:usual] && apps.count > 1) [menu addItem:NSMenuItem.separatorItem];
    }
    if (!apps.count) [menu addItemWithTitle:@"No Applications" action:nil keyEquivalent:@""];
}

#pragma mark Quick Look
- (BOOL)acceptsPreviewPanelControl:(QLPreviewPanel *)panel { (void)panel; return YES; }
- (void)beginPreviewPanelControl:(QLPreviewPanel *)panel { panel.dataSource = self; panel.delegate = self; }
- (void)endPreviewPanelControl:(QLPreviewPanel *)panel { panel.dataSource = nil; panel.delegate = nil; }
- (NSInteger)numberOfPreviewItemsInPreviewPanel:(QLPreviewPanel *)panel { (void)panel; return self.preview ? 1 : 0; }
- (id<QLPreviewItem>)previewPanel:(QLPreviewPanel *)panel previewItemAtIndex:(NSInteger)i { (void)panel; (void)i; return self.preview; }
- (NSRect)previewPanel:(QLPreviewPanel *)panel sourceFrameOnScreenForPreviewItem:(id<QLPreviewItem>)item {
    (void)panel; (void)item;
    return self.preview_from;
}
// Arrow keys keep moving through the map while the preview is open, as they do in Finder.
- (BOOL)previewPanel:(QLPreviewPanel *)panel handleEvent:(NSEvent *)event {
    (void)panel;
    if (event.type != NSEventTypeKeyDown || event.keyCode < 123 || event.keyCode > 126) return NO;
    post_event(EV_COMMAND, 1000 + event.keyCode, 0, 0, 0, nil);
    return YES;
}

#pragma mark Dragging
- (NSDragOperation)draggingSession:(NSDraggingSession *)s sourceOperationMaskForDraggingContext:(NSDraggingContext)c {
    (void)s; (void)c;
    // Never Move: a drop in Finder copies, so the only way out of a folder is the Trash.
    return NSDragOperationCopy | NSDragOperationGeneric | (self.may_trash ? NSDragOperationDelete : 0);
}
- (void)draggingSession:(NSDraggingSession *)s endedAtPoint:(NSPoint)p operation:(NSDragOperation)op {
    (void)s; (void)p;
    [NSApp.windows enumerateObjectsUsingBlock:^(NSWindow *w, NSUInteger i, BOOL *stop) {
        (void)i; (void)stop;
        for (NSView *v in [w.contentView.subviews copy])
            if ([v.identifier isEqual:@"trash"]) [v removeFromSuperview];
    }];
    // The drag took the mouse-up for itself; the window still needs one to let go of the cell.
    NSEvent *up = [NSEvent mouseEventWithType:NSEventTypeLeftMouseUp location:g_mouse.locationInWindow modifierFlags:0
                                    timestamp:NSProcessInfo.processInfo.systemUptime windowNumber:g_window.windowNumber
                                      context:nil eventNumber:0 clickCount:1 pressure:0];
    [NSApp postEvent:up atStart:NO];
    post_event(EV_DRAG_ENDED, op == NSDragOperationDelete, 0, 0, 0, nil);
}
@end

// One line per item: tag, state, title, shortcut. A title starting with ">" opens a submenu and
// "<" closes it; "-" is a separator.
static void fill_menu(NSMenu *root, NSString *spec, SEL action, void (^submenu)(NSString *, NSMenu *)) {
    NSMutableArray<NSMenu *> *stack = [NSMutableArray arrayWithObject:root];
    for (NSString *line in [spec componentsSeparatedByString:@"\n"]) {
        NSArray<NSString *> *f = [line componentsSeparatedByString:@"\t"];
        if (f.count < 4) continue;
        NSString *title = f[2], *key = f[3];
        NSMenu *menu = stack.lastObject;
        if ([title isEqual:@"-"]) { [menu addItem:NSMenuItem.separatorItem]; continue; }
        if ([title isEqual:@"<"]) { [stack removeLastObject]; continue; }
        if ([title hasPrefix:@">"]) {
            NSMenu *sub = [[NSMenu alloc] initWithTitle:[title substringFromIndex:1]];
            sub.autoenablesItems = menu.autoenablesItems;
            [menu addItemWithTitle:sub.title action:nil keyEquivalent:@""].submenu = sub;
            if (submenu) submenu(sub.title, sub);
            [stack addObject:sub];
            continue;
        }
        // "!" leaves the key press to the window, where a search field may want it.
        bool soft = [key hasPrefix:@"!"];
        if (soft) key = [key substringFromIndex:1];
        NSEventModifierFlags mods = 0;
        while (key.length > 1) {
            unichar c = [key characterAtIndex:0];
            if (c == '@') mods |= NSEventModifierFlagCommand;
            else if (c == '~') mods |= NSEventModifierFlagOption;
            else if (c == '$') mods |= NSEventModifierFlagShift;
            else if (c == '^') mods |= NSEventModifierFlagControl;
            else break;
            key = [key substringFromIndex:1];
        }
        if ([key isEqual:@"up"]) key = [NSString stringWithFormat:@"%C", (unichar)NSUpArrowFunctionKey];
        if ([key isEqual:@"down"]) key = [NSString stringWithFormat:@"%C", (unichar)NSDownArrowFunctionKey];
        if ([key isEqual:@"delete"]) key = [NSString stringWithFormat:@"%C", (unichar)NSBackspaceCharacter];
        if ([key isEqual:@"space"]) key = @" ";
        NSMenuItem *it = [menu addItemWithTitle:title action:action keyEquivalent:key];
        it.keyEquivalentModifierMask = mods;
        it.target = g_target;
        it.tag = f[0].integerValue;
        it.representedObject = soft ? @"soft" : nil;
        it.enabled = ![f[1] isEqual:@"-"];
        it.state = [f[1] isEqual:@"x"] ? NSControlStateValueOn : NSControlStateValueOff;
    }
}

// Adds the app's commands to the menu bar the window toolkit already built.
static void build_menu_bar(NSString *spec) {
    NSMenu *made = [[NSMenu alloc] initWithTitle:@""];
    fill_menu(made, spec, @selector(command:), nil);
    NSMenu *bar = NSApp.mainMenu;
    for (NSMenuItem *top in [made.itemArray copy]) {
        NSMenu *into = nil;
        if ([top.title isEqual:@"App"]) into = bar.itemArray.firstObject.submenu;
        for (NSMenuItem *have in bar.itemArray)
            if (!into && [have.submenu.title isEqual:top.title]) into = have.submenu;
        if (into) {
            bool after = [top.title isEqual:@"Edit"];
            NSArray *items = [top.submenu.itemArray copy];
            [top.submenu removeAllItems];
            NSInteger at = after ? into.numberOfItems : 0;
            for (NSMenuItem *it in items) [into insertItem:it atIndex:at++];
            continue;
        }
        [made removeItem:top];
        NSInteger at = [top.title isEqual:@"File"] ? 1 : bar.numberOfItems - 1;
        [bar insertItem:top atIndex:at];
    }
    NSMenu *app = bar.itemArray.firstObject.submenu;
    NSMenuItem *about = [[NSMenuItem alloc] initWithTitle:[@"About " stringByAppendingString:NSProcessInfo.processInfo.processName]
                                                   action:@selector(orderFrontStandardAboutPanel:) keyEquivalent:@""];
    [app insertItem:about atIndex:0];
}

void plat_menu_state(uint64_t enabled, uint64_t checked) { g_enabled = enabled; g_checked = checked; }

// Shows a menu and waits for a choice. Answers its tag, or 0.
int64_t plat_menu(const uint8_t *spec, size_t n, const uint8_t *path, size_t path_n, double x, double y) {
    NSView *view = g_view;
    if (!view) return 0;
    NSMenu *menu = [[NSMenu alloc] initWithTitle:@""];
    menu.autoenablesItems = NO;
    g_target.chosen = 0;
    g_target.open_with = url_of(path, path_n);
    fill_menu(menu, str(spec, n), @selector(pick:), ^(NSString *title, NSMenu *sub) {
        if ([title isEqual:@"Open With"]) sub.delegate = g_target;
    });
    [menu popUpMenuPositioningItem:nil atLocation:NSMakePoint(x, y) inView:view];
    return g_target.chosen;
}

#pragma mark - Window

static int64_t look(void) {
    NSString *name = [NSApp.effectiveAppearance bestMatchFromAppearancesWithNames:@[NSAppearanceNameAqua, NSAppearanceNameDarkAqua]];
    NSWorkspace *ws = NSWorkspace.sharedWorkspace;
    return ([name isEqual:NSAppearanceNameDarkAqua] ? 1 : 0)
        | (ws.accessibilityDisplayShouldReduceMotion ? 2 : 0)
        | (ws.accessibilityDisplayShouldIncreaseContrast ? 4 : 0);
}

int64_t plat_look(void) {
    // Platelet reopens its last folder itself; AppKit's own restoring would only add its question about
    // reopening windows after a crash, in the way of the first window.
    [NSUserDefaults.standardUserDefaults registerDefaults:@{ @"ApplePersistenceIgnoreState": @YES }];
    [NSApplication sharedApplication];
    return look();
}

@interface PlatWatcher : NSObject
@end
@implementation PlatWatcher
- (void)observeValueForKeyPath:(NSString *)k ofObject:(id)o change:(NSDictionary *)c context:(void *)x {
    (void)k; (void)o; (void)c; (void)x;
    post_event(EV_LOOK, look(), 0, 0, 0, nil);
}
@end

static NSView *find_view(NSView *root, NSString *cls) {
    if ([root.className isEqual:cls]) return root;
    for (NSView *v in root.subviews) {
        NSView *found = find_view(v, cls);
        if (found) return found;
    }
    return nil;
}

// Takes over the window once the toolkit has opened it.
bool plat_adopt(const uint8_t *menu, size_t n) {
    for (NSWindow *w in NSApp.windows) {
        NSView *v = find_view(w.contentView, @"UiMetalView");
        if (v) { g_window = w; g_view = v; break; }
    }
    if (!g_view) return false;
    g_target = [PlatTarget new];
    build_menu_bar(str(menu, n));
    [g_window setFrameUsingName:@"Main"];
    [g_window setFrameAutosaveName:@"Main"];
    g_target.nextResponder = g_window.nextResponder;
    g_window.nextResponder = g_target;

    [NSAppleEventManager.sharedAppleEventManager setEventHandler:g_target andSelector:@selector(quit:reply:)
                                                   forEventClass:kCoreEventClass andEventID:kAEQuitApplication];

    // In full screen the system's own empty toolbar would come to lie over the one Platelet draws.
    NSNotificationCenter *own = NSNotificationCenter.defaultCenter;
    [own addObserverForName:NSWindowWillEnterFullScreenNotification object:g_window queue:nil
                 usingBlock:^(NSNotification *note) { (void)note; g_window.toolbar.visible = NO; }];
    [own addObserverForName:NSWindowDidExitFullScreenNotification object:g_window queue:nil
                 usingBlock:^(NSNotification *note) { (void)note; g_window.toolbar.visible = YES; }];

    static PlatWatcher *watcher;
    watcher = [PlatWatcher new];
    [NSApp addObserver:watcher forKeyPath:@"effectiveAppearance" options:0 context:nil];
    NSNotificationCenter *nc = NSWorkspace.sharedWorkspace.notificationCenter;
    [nc addObserverForName:NSWorkspaceAccessibilityDisplayOptionsDidChangeNotification object:nil queue:nil
                usingBlock:^(NSNotification *note) { (void)note; post_event(EV_LOOK, look(), 0, 0, 0, nil); }];
    for (NSString *name in @[NSWorkspaceDidMountNotification, NSWorkspaceDidUnmountNotification, NSWorkspaceDidRenameVolumeNotification])
        [nc addObserverForName:name object:nil queue:nil
                    usingBlock:^(NSNotification *note) { (void)note; post_event(EV_MOUNTS, 0, 0, 0, 0, nil); }];

    NSEventMask mask = NSEventMaskRightMouseDown | NSEventMaskLeftMouseDown | NSEventMaskMagnify | NSEventMaskSmartMagnify | NSEventMaskSwipe;
    [NSEvent addLocalMonitorForEventsMatchingMask:mask handler:^NSEvent *(NSEvent *e) {
        NSView *view = g_view;
        if (!view || e.window != view.window) return e;
        NSPoint p = [view convertPoint:e.locationInWindow fromView:nil];
        bool control = e.type == NSEventTypeLeftMouseDown && (e.modifierFlags & NSEventModifierFlagControl);
        if (e.type == NSEventTypeRightMouseDown || control) {
            post_event(EV_CONTEXT, 0, 0, p.x, p.y, nil);
            return nil;
        }
        if (e.type == NSEventTypeLeftMouseDown) g_mouse = e;
        else if (e.type == NSEventTypeMagnify) post_event(EV_MAGNIFY, (int64_t)(e.magnification * 10000), e.phase == NSEventPhaseBegan, p.x, p.y, nil);
        else if (e.type == NSEventTypeSmartMagnify) post_event(EV_MAGNIFY, 10000, 2, p.x, p.y, nil);
        return e;
    }];
    return true;
}

void plat_title(const uint8_t *p, size_t n) { g_window.title = str(p, n); }

#pragma mark - Dragging to the Trash

// The bottom bar turns into this while something is being dragged. It is a plain AppKit view
// because the drag runs its own loop, during which the window toolkit does not draw.
@interface PlatTrashBar : NSView
@property NSTextField *label;
@property NSImageView *icon;
@property bool over;
@end
@implementation PlatTrashBar
- (instancetype)initWithFrame:(NSRect)frame {
    self = [super initWithFrame:frame];
    self.identifier = @"trash";
    self.wantsLayer = YES;
    self.icon = [NSImageView imageViewWithImage:[NSImage imageWithSystemSymbolName:@"trash" accessibilityDescription:nil]];
    self.label = [NSTextField labelWithString:@"Move to Trash"];
    self.label.font = [NSFont systemFontOfSize:13 weight:NSFontWeightMedium];
    NSStackView *row = [NSStackView stackViewWithViews:@[self.icon, self.label]];
    row.spacing = 6;
    row.translatesAutoresizingMaskIntoConstraints = NO;
    [self addSubview:row];
    [row.centerXAnchor constraintEqualToAnchor:self.centerXAnchor].active = YES;
    [row.centerYAnchor constraintEqualToAnchor:self.centerYAnchor].active = YES;
    NSBox *line = [[NSBox alloc] initWithFrame:NSMakeRect(0, frame.size.height - 1, frame.size.width, 1)];
    line.boxType = NSBoxSeparator;
    [self addSubview:line];
    [self registerForDraggedTypes:@[NSPasteboardTypeFileURL]];
    return self;
}
- (BOOL)wantsUpdateLayer { return YES; }
- (void)updateLayer {
    [self.effectiveAppearance performAsCurrentDrawingAppearance:^{
        self.layer.backgroundColor = (self.over ? NSColor.controlAccentColor : NSColor.windowBackgroundColor).CGColor;
    }];
    NSColor *ink = self.over ? NSColor.alternateSelectedControlTextColor : NSColor.labelColor;
    self.label.textColor = ink;
    self.icon.contentTintColor = ink;
}
- (NSDragOperation)draggingEntered:(id<NSDraggingInfo>)info {
    if (info.draggingSource != g_target) return NSDragOperationNone;
    self.over = true;
    self.needsDisplay = YES;
    return NSDragOperationDelete;
}
- (void)draggingExited:(id<NSDraggingInfo>)info { (void)info; self.over = false; self.needsDisplay = YES; }
- (BOOL)performDragOperation:(id<NSDraggingInfo>)info { (void)info; return YES; }
@end

// Starts a real file drag, so any app can take the file. The bar at x, y, w, h appears only when
// the file may go to the Trash.
bool plat_drag(const uint8_t *path, size_t n, bool may_trash, double x, double y, double w, double h) {
    NSView *view = g_view;
    NSURL *url = url_of(path, n);
    if (!view || !url || !g_mouse) return false;
    g_target.may_trash = may_trash;
    NSDraggingItem *item = [[NSDraggingItem alloc] initWithPasteboardWriter:url];
    NSImage *icon = [NSWorkspace.sharedWorkspace iconForFile:url.path];
    NSPoint at = [view convertPoint:g_mouse.locationInWindow fromView:nil];
    [item setDraggingFrame:NSMakeRect(at.x - 24, at.y - 24, 48, 48) contents:icon];
    if (may_trash) {
        NSView *root = g_window.contentView;
        NSRect bar = [root convertRect:NSMakeRect(x, y, w, h) fromView:view];
        [root addSubview:[[PlatTrashBar alloc] initWithFrame:bar]];
    }
    NSDraggingSession *s = [view beginDraggingSessionWithItems:@[item] event:g_mouse source:g_target];
    s.animatesToStartingPositionsOnCancelOrFail = YES;
    return true;
}

#pragma mark - Files

void plat_open(const uint8_t *path, size_t n) {
    NSURL *u = url_of(path, n);
    if (u) [NSWorkspace.sharedWorkspace openURL:u];
}

void plat_open_link(const uint8_t *link, size_t n) {
    NSString *s = str(link, n);
    NSURL *u = [s hasPrefix:@"/"] ? [NSURL fileURLWithPath:s] : [NSURL URLWithString:s];
    if (u) [NSWorkspace.sharedWorkspace openURL:u];
}

// The name of an installed app, or nothing.
size_t plat_app_name(const uint8_t *bundle, size_t n) {
    NSURL *u = [NSWorkspace.sharedWorkspace URLForApplicationWithBundleIdentifier:str(bundle, n)];
    if (!u) return answer(nil);
    NSString *name = [NSFileManager.defaultManager displayNameAtPath:u.path];
    if ([name.pathExtension isEqual:@"app"]) name = name.stringByDeletingPathExtension;
    return answer([name dataUsingEncoding:NSUTF8StringEncoding]);
}

void plat_open_app(const uint8_t *bundle, size_t n) {
    NSURL *u = [NSWorkspace.sharedWorkspace URLForApplicationWithBundleIdentifier:str(bundle, n)];
    if (u) [NSWorkspace.sharedWorkspace openApplicationAtURL:u configuration:[NSWorkspaceOpenConfiguration configuration] completionHandler:nil];
}

void plat_reveal(const uint8_t *path, size_t n) {
    NSURL *u = url_of(path, n);
    if (u) [NSWorkspace.sharedWorkspace activateFileViewerSelectingURLs:@[u]];
}

// Finder's own Services entry opens its Info window without asking for control over Finder.
bool plat_info(const uint8_t *path, size_t n) {
    NSURL *u = url_of(path, n);
    if (!u) return false;
    NSPasteboard *pb = [NSPasteboard pasteboardWithUniqueName];
    [pb writeObjects:@[u]];
    bool shown = NSPerformService(@"Finder/Show Info", pb);
    [pb releaseGlobally];
    return shown;
}

void plat_copy(const uint8_t *path, size_t n, bool as_text) {
    NSURL *u = url_of(path, n);
    if (!u) return;
    NSPasteboard *pb = NSPasteboard.generalPasteboard;
    [pb clearContents];
    [pb writeObjects:@[as_text ? u.path : u]];
}

void plat_quick_look(const uint8_t *path, size_t n, bool toggle, double x, double y, double w, double h) {
    bool shown = QLPreviewPanel.sharedPreviewPanelExists && QLPreviewPanel.sharedPreviewPanel.visible;
    if (!shown && !toggle) return;
    g_target.preview = url_of(path, n);
    NSView *view = g_view;
    g_target.preview_from = view ? [view.window convertRectToScreen:[view convertRect:NSMakeRect(x, y, w, h) toView:nil]] : NSZeroRect;
    QLPreviewPanel *panel = QLPreviewPanel.sharedPreviewPanel;
    if (shown && (toggle || !g_target.preview)) [panel orderOut:nil];
    else if (shown) [panel reloadData];
    else if (g_target.preview) [panel makeKeyAndOrderFront:nil];
}

void plat_pick_folder(void) {
    NSOpenPanel *panel = [NSOpenPanel openPanel];
    panel.canChooseDirectories = YES;
    panel.canChooseFiles = NO;
    panel.prompt = @"Scan";
    [panel beginSheetModalForWindow:g_window completionHandler:^(NSModalResponse r) {
        if (r == NSModalResponseOK && panel.URL) post_event(EV_PICKED, 0, 0, 0, 0, bytes_of(panel.URL));
    }];
}

// Asks as a sheet and answers later. With an empty verb it only tells.
void plat_ask(const uint8_t *title, size_t tn, const uint8_t *text, size_t n, const uint8_t *verb, size_t vn, int64_t token) {
    NSAlert *alert = [NSAlert new];
    alert.messageText = str(title, tn);
    alert.informativeText = str(text, n);
    if (vn) {
        [alert addButtonWithTitle:str(verb, vn)];
        [alert addButtonWithTitle:@"Cancel"];
    }
    if (!g_window) return;
    [alert beginSheetModalForWindow:g_window completionHandler:^(NSModalResponse r) {
        post_event(EV_ANSWER, token, vn && r == NSAlertFirstButtonReturn, 0, 0, nil);
    }];
}

// Opens a file's folder without following a link anywhere on the way there.
static int open_parent(const uint8_t *path, size_t n, char *name, size_t cap) {
    char full[PATH_MAX * 4];
    if (n == 0 || n >= sizeof full || path[0] != '/') { errno = EINVAL; return -1; }
    memcpy(full, path, n);
    full[n] = 0;
    char *slash = strrchr(full, '/');
    if (!slash || !slash[1] || strlcpy(name, slash + 1, cap) >= cap) { errno = EINVAL; return -1; }
    slash[slash == full ? 1 : 0] = 0;
    return open(full, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW_ANY);
}

static void fill_identity(const struct stat *st, int64_t *nums) {
    nums[0] = st->st_dev;
    nums[1] = (int64_t)st->st_ino;
    nums[2] = st->st_mode & S_IFMT;
    nums[3] = st->st_size;
    nums[4] = st->st_mtimespec.tv_sec;
    nums[5] = st->st_ctimespec.tv_sec;
}

// What stands at a path right now. Answers 0, or an errno.
int64_t plat_identity(const uint8_t *path, size_t n, int64_t *nums, size_t count) {
    char name[NAME_MAX * 4];
    if (count < 9) return EINVAL;
    int dir = open_parent(path, n, name, sizeof name);
    if (dir < 0) return errno;
    struct stat st;
    int r = fstatat(dir, name, &st, AT_SYMLINK_NOFOLLOW) == 0 ? 0 : errno;
    if (r == 0) {
        fill_identity(&st, nums);
        nums[6] = (st.st_flags & (SF_RESTRICTED | SF_IMMUTABLE | SF_NOUNLINK | UF_IMMUTABLE | UF_DATAVAULT)) != 0;
        nums[7] = faccessat(dir, ".", W_OK | X_OK, AT_EACCESS) == 0;
        nums[8] = st.st_flags & SF_DATALESS ? 1 : 0;
    }
    close(dir);
    return r;
}

// Moves one item to the Trash, if it is still exactly the item described by `want`. Answers 0
// with its new path as the text, -1 when something else stands there now, or 1 with the reason.
int64_t plat_trash(const uint8_t *path, size_t n, const int64_t *want, size_t count) {
    int64_t now[9];
    g_text = nil;
    if (count < 6 || plat_identity(path, n, now, 9) != 0) return -1;
    if (memcmp(now, want, 6 * sizeof *now) != 0) return -1;
    if (now[6] || !now[7]) { answer([@"It is protected by macOS." dataUsingEncoding:NSUTF8StringEncoding]); return 1; }
    NSError *err;
    NSURL *result;
    if (![NSFileManager.defaultManager trashItemAtURL:url_of(path, n) resultingItemURL:&result error:&err]) {
        answer([err.localizedDescription dataUsingEncoding:NSUTF8StringEncoding]);
        return 1;
    }
    answer(bytes_of(result));
    return 0;
}

// Puts a trashed item back, and never over something else.
bool plat_put_back(const uint8_t *from, size_t n, const uint8_t *to, size_t to_n) {
    NSURL *a = url_of(from, n), *b = url_of(to, to_n);
    return a && b && renamex_np(a.fileSystemRepresentation, b.fileSystemRepresentation, RENAME_EXCL) == 0;
}

size_t plat_canonical(const uint8_t *path, size_t n) {
    char out[PATH_MAX];
    NSURL *u = url_of(path, n);
    if (!u || !realpath(u.fileSystemRepresentation, out)) return 0;
    // The data volume's own mount point is the same place as "/", and "/" is the name people know.
    const char *data = "/System/Volumes/Data";
    size_t dn = strlen(data);
    const char *p = out;
    if (strncmp(out, data, dn) == 0 && (out[dn] == '/' || !out[dn])) p = out[dn] ? out + dn : "/";
    return answer([NSData dataWithBytes:p length:strlen(p)]);
}

#pragma mark - Volumes

static NSString *device_of(const char *path) {
    struct statfs fs;
    if (statfs(path, &fs) != 0) return @"";
    NSString *dev = @(fs.f_mntfromname).lastPathComponent;
    // A sealed system volume is mounted from a snapshot: disk3s1s1 stands for disk3s1.
    NSArray *parts = [dev componentsSeparatedByString:@"s"];
    if (parts.count > 3) dev = [[parts subarrayWithRange:NSMakeRange(0, 3)] componentsJoinedByString:@"s"];
    return dev;
}

// Each volume as name, path, device, total, free, free after purging, and "1" when built in.
size_t plat_volumes(void) {
    NSArray *keys = @[NSURLVolumeLocalizedNameKey, NSURLVolumeTotalCapacityKey, NSURLVolumeAvailableCapacityKey,
                      NSURLVolumeAvailableCapacityForImportantUsageKey, NSURLVolumeIsInternalKey, NSURLVolumeIsBrowsableKey, NSURLVolumeIsLocalKey];
    NSMutableData *out = [NSMutableData new];
    for (NSURL *u in [NSFileManager.defaultManager mountedVolumeURLsIncludingResourceValuesForKeys:keys
                                                                                          options:NSVolumeEnumerationSkipHiddenVolumes]) {
        NSDictionary *v = [u resourceValuesForKeys:keys error:nil];
        if (![v[NSURLVolumeIsBrowsableKey] boolValue]) continue;
        put(out, v[NSURLVolumeLocalizedNameKey]);
        put(out, u.path);
        put(out, device_of(u.fileSystemRepresentation));
        put(out, [v[NSURLVolumeTotalCapacityKey] stringValue]);
        put(out, [v[NSURLVolumeAvailableCapacityKey] stringValue]);
        put(out, [v[NSURLVolumeAvailableCapacityForImportantUsageKey] stringValue]);
        put(out, [v[NSURLVolumeIsInternalKey] boolValue] ? @"1" : @"");
    }
    return answer(out);
}

// Every mount that a scan of the startup disk should not enter: other disks, and the second name
// of the data volume, and Time Machine's local snapshots, which mount as soon as a scan walks in.
size_t plat_foreign_mounts(void) {
    struct statfs *all;
    int n = getmntinfo(&all, MNT_NOWAIT);
    NSString *home = [device_of("/") componentsSeparatedByString:@"s"][1];
    NSMutableData *out = [NSMutableData new];
    put(out, @"/System/Volumes/Data");
    put(out, @"/Volumes/com.apple.TimeMachine.localsnapshots");
    for (int i = 0; i < n; i++) {
        // A snapshot's source is "name@/dev/disk3s5": the same disk, but not a volume of its own.
        NSString *from = @(all[i].f_mntfromname);
        NSArray *parts = [from.lastPathComponent componentsSeparatedByString:@"s"];
        bool same = [from hasPrefix:@"/dev/"] && parts.count > 1 && [parts[0] isEqual:@"di"] && [parts[1] isEqual:home];
        if (!same && strcmp(all[i].f_mntonname, "/") != 0) put(out, @(all[i].f_mntonname));
    }
    return answer(out);
}

static id diskutil(NSArray *args) {
    NSTask *task = [NSTask new];
    task.executableURL = [NSURL fileURLWithPath:@"/usr/sbin/diskutil"];
    task.arguments = args;
    NSPipe *pipe = [NSPipe pipe];
    task.standardOutput = pipe;
    task.standardError = NSFileHandle.fileHandleWithNullDevice;
    if (![task launchAndReturnError:nil]) return nil;
    NSData *data = [pipe.fileHandleForReading readDataToEndOfFile];
    [task waitUntilExit];
    return [NSPropertyListSerialization propertyListWithData:data options:0 format:nil error:nil];
}

static NSString *flag(id v) { return v ? ([v boolValue] ? @"1" : @"0") : @""; }

// Posts the snapshots of one device: name, UUID, XID, purgeable, and whether it stops the
// container from shrinking. An unknown value is empty.
void plat_snapshots(const uint8_t *device, size_t n) {
    NSString *dev = str(device, n);
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        NSDictionary *d = diskutil(@[@"apfs", @"listSnapshots", @"-plist", dev]);
        NSMutableData *out = [NSMutableData new];
        put(out, dev);
        for (NSDictionary *s in d[@"Snapshots"]) {
            put(out, s[@"SnapshotName"]);
            put(out, s[@"SnapshotUUID"]);
            put(out, [s[@"SnapshotXID"] stringValue]);
            put(out, flag(s[@"Purgeable"]));
            put(out, flag(s[@"LimitingContainerShrink"]));
        }
        post_event(EV_SNAPSHOTS, d != nil, 0, 0, 0, out);
    });
}

// Posts the volumes sharing a device's container: capacity and free space first, then each
// volume's name, device, role and space in use.
void plat_container(const uint8_t *device, size_t n) {
    NSString *dev = str(device, n);
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        NSDictionary *d = diskutil(@[@"apfs", @"list", @"-plist"]);
        NSMutableData *out = [NSMutableData new];
        for (NSDictionary *c in d[@"Containers"]) {
            bool ours = false;
            for (NSDictionary *v in c[@"Volumes"]) ours |= [v[@"DeviceIdentifier"] isEqual:dev];
            if (!ours) continue;
            put(out, dev);
            put(out, [c[@"CapacityCeiling"] stringValue]);
            put(out, [c[@"CapacityFree"] stringValue]);
            for (NSDictionary *v in c[@"Volumes"]) {
                put(out, v[@"Name"]);
                put(out, v[@"DeviceIdentifier"]);
                put(out, [v[@"Roles"] firstObject]);
                put(out, [v[@"CapacityInUse"] stringValue]);
            }
        }
        post_event(EV_CONTAINER, out.length > 0, 0, 0, 0, out);
    });
}

#pragma mark - Changes since last time

static FSEventStreamRef g_stream;
static dispatch_queue_t g_queue;

static void on_changes(ConstFSEventStreamRef stream, void *ctx, size_t n, void *paths, const FSEventStreamEventFlags *flags, const FSEventStreamEventId *ids) {
    (void)stream;
    NSMutableData *out = [NSMutableData new];
    bool lost = false, caught_up = false;
    for (size_t i = 0; i < n; i++) {
        if (flags[i] & (kFSEventStreamEventFlagKernelDropped | kFSEventStreamEventFlagUserDropped | kFSEventStreamEventFlagEventIdsWrapped | kFSEventStreamEventFlagRootChanged)) lost = true;
        if (flags[i] & kFSEventStreamEventFlagHistoryDone) { caught_up = true; continue; }
        const char *p = ((const char **)paths)[i];
        const char *data = "/System/Volumes/Data/";
        if (strncmp(p, data, strlen(data)) == 0) p += strlen(data) - 1;
        // A folder that must be read all the way down is marked with a trailing "//".
        [out appendBytes:p length:strlen(p)];
        if (flags[i] & kFSEventStreamEventFlagMustScanSubDirs) [out appendBytes:"//" length:2];
        [out appendBytes:"" length:1];
    }
    post_event(EV_CHANGED, (int64_t)FSEventStreamGetLatestEventId(stream), (lost ? 1 : 0) | (caught_up ? 2 : 0) | ((int64_t)(intptr_t)ctx << 2), 0, 0, out);
    (void)ids;
}

void plat_unwatch(void) {
    if (!g_stream) return;
    FSEventStreamStop(g_stream);
    FSEventStreamInvalidate(g_stream);
    FSEventStreamRelease(g_stream);
    g_stream = NULL;
}

// Reports folders that changed under `path` since event `since`, and from then on. `token` comes
// back with each report.
bool plat_watch(const uint8_t *path, size_t n, uint64_t since, int64_t token) {
    plat_unwatch();
    NSURL *u = url_of(path, n);
    if (!u) return false;
    if (!g_queue) g_queue = dispatch_queue_create("plat.changes", DISPATCH_QUEUE_SERIAL);
    FSEventStreamContext ctx = {.info = (void *)(intptr_t)token};
    g_stream = FSEventStreamCreate(NULL, on_changes, &ctx, (__bridge CFArrayRef)@[u.path], since ?: kFSEventStreamEventIdSinceNow, 2.0, kFSEventStreamCreateFlagWatchRoot);
    if (!g_stream) return false;
    FSEventStreamSetDispatchQueue(g_stream, g_queue);
    return FSEventStreamStart(g_stream);
}

// The journal's identity and its newest event. A different identity means saved event numbers
// mean nothing.
uint64_t plat_journal(const uint8_t *path, size_t n, uint64_t *hi, uint64_t *lo) {
    *hi = *lo = 0;
    NSURL *u = url_of(path, n);
    struct stat st;
    if (!u || stat(u.fileSystemRepresentation, &st) != 0) return 0;
    CFUUIDRef id = FSEventsCopyUUIDForDevice(st.st_dev);
    if (!id) return 0;
    CFUUIDBytes b = CFUUIDGetUUIDBytes(id);
    memcpy(hi, &b, 8);
    memcpy(lo, (const uint8_t *)&b + 8, 8);
    CFRelease(id);
    return FSEventsGetCurrentEventId();
}

#pragma mark - Updates

size_t plat_version(void) {
    return answer([NSBundle.mainBundle.infoDictionary[@"CFBundleShortVersionString"] ?: @"" dataUsingEncoding:NSUTF8StringEncoding]);
}

void plat_check_update(bool asked) {
    NSURL *url = [NSURL URLWithString:@"https://api.github.com/repos/LegendarySpy/Platelet/releases/latest"];
    NSURLRequest *request = [NSURLRequest requestWithURL:url cachePolicy:NSURLRequestReloadIgnoringLocalCacheData timeoutInterval:10];
    [[NSURLSession.sharedSession dataTaskWithRequest:request completionHandler:^(NSData *data, NSURLResponse *response, NSError *error) {
        (void)error;
        post_event(EV_LATEST, asked, 0, 0, 0, ((NSHTTPURLResponse *)response).statusCode == 200 ? data : nil);
    }] resume];
}

static bool run(NSString *tool, NSArray<NSString *> *arguments) {
    NSTask *task = [NSTask new];
    task.executableURL = [NSURL fileURLWithPath:tool];
    task.arguments = arguments;
    task.standardOutput = task.standardError = NSFileHandle.fileHandleWithNullDevice;
    if (![task launchAndReturnError:nil]) return false;
    [task waitUntilExit];
    return task.terminationStatus == 0;
}

// Whether an app is whole and signed by the developer who signed this one. A copy built without a
// developer's signature matches only itself.
static bool same_signer(NSURL *app) {
    SecCodeRef me = NULL;
    SecStaticCodeRef mine = NULL, theirs = NULL;
    SecRequirementRef same = NULL;
    bool ok = SecCodeCopySelf(kSecCSDefaultFlags, &me) == errSecSuccess && SecCodeCopyStaticCode(me, kSecCSDefaultFlags, &mine) == errSecSuccess
        && SecCodeCopyDesignatedRequirement(mine, kSecCSDefaultFlags, &same) == errSecSuccess
        && SecStaticCodeCreateWithPath((__bridge CFURLRef)app, kSecCSDefaultFlags, &theirs) == errSecSuccess
        && SecStaticCodeCheckValidity(theirs, kSecCSCheckAllArchitectures | kSecCSStrictValidate | kSecCSCheckNestedCode, same) == errSecSuccess;
    if (me) CFRelease(me);
    if (mine) CFRelease(mine);
    if (theirs) CFRelease(theirs);
    if (same) CFRelease(same);
    return ok;
}

// Swaps this app for the one in a disk image.
static bool replace_self(NSData *image) {
    NSFileManager *files = NSFileManager.defaultManager;
    NSURL *here = NSBundle.mainBundle.bundleURL;
    NSURL *folder = [files URLForDirectory:NSItemReplacementDirectory inDomain:NSUserDomainMask appropriateForURL:here create:YES error:nil];
    if (!folder) return false;
    NSURL *packed = [folder URLByAppendingPathComponent:@"Platelet.dmg"], *disk = [folder URLByAppendingPathComponent:@"disk"], *fresh = [folder URLByAppendingPathComponent:@"Platelet.app"];
    bool done = [image writeToURL:packed atomically:NO]
        && run(@"/usr/bin/hdiutil", @[@"attach", @"-nobrowse", @"-readonly", @"-noautoopen", @"-mountpoint", disk.path, packed.path]);
    if (done) {
        done = run(@"/usr/bin/ditto", @[[disk URLByAppendingPathComponent:@"Platelet.app"].path, fresh.path]);
        run(@"/usr/bin/hdiutil", @[@"detach", @"-force", disk.path]);
    }
    done = done && same_signer(fresh)
        && [files replaceItemAtURL:here withItemAtURL:fresh backupItemName:nil options:NSFileManagerItemReplacementUsingNewMetadataOnly resultingItemURL:nil error:nil];
    [files removeItemAtURL:folder error:nil];
    return done;
}

void plat_install_update(const uint8_t *url, size_t n, const uint8_t *sha256, size_t sn) {
    NSString *want = str(sha256, sn);
    [[NSURLSession.sharedSession dataTaskWithURL:[NSURL URLWithString:str(url, n)] completionHandler:^(NSData *image, NSURLResponse *response, NSError *error) {
        (void)response; (void)error;
        uint8_t sum[CC_SHA256_DIGEST_LENGTH];
        CC_SHA256(image.bytes, (CC_LONG)image.length, sum);
        NSMutableString *have = [NSMutableString new];
        for (size_t i = 0; i < sizeof sum; i++) [have appendFormat:@"%02x", sum[i]];
        post_event(EV_INSTALLED, image && [have isEqual:want] && replace_self(image), 0, 0, 0, nil);
    }] resume];
}

void plat_relaunch(void) {
    NSString *wait = @"while kill -0 $0 2>/dev/null; do sleep 0.1; done; open \"$1\"";
    [NSTask launchedTaskWithExecutableURL:[NSURL fileURLWithPath:@"/bin/sh"] arguments:@[@"-c", wait, @(getpid()).stringValue, NSBundle.mainBundle.bundlePath] error:nil terminationHandler:nil];
}

#pragma mark - Odds and ends

size_t plat_setting(const uint8_t *key, size_t n) {
    NSString *v = [NSUserDefaults.standardUserDefaults stringForKey:str(key, n)];
    return answer([v ?: @"" dataUsingEncoding:NSUTF8StringEncoding]);
}

void plat_set_setting(const uint8_t *key, size_t n, const uint8_t *value, size_t vn) {
    [NSUserDefaults.standardUserDefaults setObject:str(value, vn) forKey:str(key, n)];
}

// Leaves at once: a worker stuck on a dead network volume must not keep a closed app alive.
void plat_exit(void) {
    [NSUserDefaults.standardUserDefaults synchronize];
    _exit(0);
}
