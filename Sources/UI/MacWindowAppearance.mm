#import <AppKit/AppKit.h>
#include <QQuickWindow>
#include <QGuiApplication>
#include <QDebug>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QDateTime>

void ConfigureAuralisMacWindow(QWindow* window, QObject* theme) {
    if (!window || QGuiApplication::platformName() != QStringLiteral("cocoa")) return;
    const bool darkMode = theme && theme->property("darkMode").toBool();
    NSView* view = reinterpret_cast<NSView*>(window->winId());
    NSWindow* native = view.window;
    if (!native) return;
    const auto arguments = QCoreApplication::arguments();
    const int traceIndex = arguments.indexOf(QStringLiteral("--window-state-log"));
    if (traceIndex >= 0 && traceIndex + 1 < arguments.size() && !window->property("nativeTraceInstalled").toBool()) {
        window->setProperty("nativeTraceInstalled", true);
        const auto output = arguments[traceIndex + 1] + QStringLiteral(".native.jsonl");
        void (^record)(NSString*) = ^(NSString* event) {
            const auto frame = native.frame;
            NSButton* minimizeButton = [native standardWindowButton:NSWindowMiniaturizeButton];
            // Read only, and only for opt-in QA. AppKit/Dock owns the effect;
            // production must never select or reproduce an animation itself.
            NSDictionary* dockPreferences = [[NSUserDefaults standardUserDefaults]
                persistentDomainForName:@"com.apple.dock"];
            NSString* effect = dockPreferences[@"mineffect"];
            QJsonObject row{{"at_utc", QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs)},
                {"event", QString::fromNSString(event)}, {"pid", double(QCoreApplication::applicationPid())},
                {"frame_x", frame.origin.x}, {"frame_y", frame.origin.y},
                {"frame_width", frame.size.width}, {"frame_height", frame.size.height},
                {"app_active", bool(NSApp.active)}, {"key_window", bool(native.keyWindow)},
                {"main_window", bool(native.mainWindow)}, {"movable", bool(native.movable)},
                {"miniaturized", bool(native.miniaturized)}, {"visible", bool(native.visible)},
                {"miniaturizable", bool(native.styleMask & NSWindowStyleMaskMiniaturizable)},
                {"minimize_button_enabled", bool(minimizeButton && minimizeButton.enabled)},
                {"animation_behavior", int(native.animationBehavior)},
                {"minimize_effect_preference", effect ? QString::fromNSString(effect) : QStringLiteral("system-default")},
                {"system_reduced_motion", bool(NSWorkspace.sharedWorkspace.accessibilityDisplayShouldReduceMotion)},
                {"style_mask", double(native.styleMask)}};
            QFile file(output);
            if (file.open(QIODevice::WriteOnly | QIODevice::Append))
                file.write(QJsonDocument(row).toJson(QJsonDocument::Compact) + "\n");
        };
        record(@"trace-installed");
        NSMutableArray* observers = [NSMutableArray array];
        for (NSString* name in @[NSWindowDidMoveNotification, NSWindowDidResizeNotification,
                                  NSWindowDidBecomeKeyNotification, NSWindowDidResignKeyNotification,
                                  NSWindowWillMiniaturizeNotification, NSWindowDidMiniaturizeNotification,
                                  NSWindowDidDeminiaturizeNotification]) {
            id token = [[NSNotificationCenter defaultCenter] addObserverForName:name object:native
                queue:[NSOperationQueue mainQueue] usingBlock:^(NSNotification* note) { record(note.name); }];
            [observers addObject:token];
        }
        NSArray* tokens = [observers copy];
        QObject::connect(window, &QObject::destroyed, [tokens] {
            for (id token in tokens) [[NSNotificationCenter defaultCenter] removeObserver:token];
            [tokens release];
        });
    }
    native.titlebarAppearsTransparent = YES;
    native.titleVisibility = NSWindowTitleVisible;
    native.titlebarSeparatorStyle = NSTitlebarSeparatorStyleNone;
    // Keep AppKit's title bar and drag region in sync with Qt's content view.
    if (native.styleMask & NSWindowStyleMaskFullSizeContentView)
        native.styleMask &= ~NSWindowStyleMaskFullSizeContentView;
    native.movable = YES;
    native.movableByWindowBackground = NO;
    // Extend the exact static page palette through AppKit's native title bar.
    // Native controls, dragging, minimization and Dock restoration remain owned
    // by AppKit. Do not change their actions or native.animationBehavior here.
    if (theme && window->width() > 0) {
        const auto nativeColor = [](const QColor& color) {
            return [NSColor colorWithSRGBRed:color.redF() green:color.greenF() blue:color.blueF() alpha:color.alphaF()];
        };
        const auto colorRole = [theme](const char* name) { return theme->property(name).value<QColor>(); };
        const CGFloat width = window->width();
        NSImage* image = [[NSImage alloc] initWithSize:NSMakeSize(width, 2)];
        [image lockFocus];
        const CGFloat stops[] = {0.0, theme->property("backgroundMidpoint").toDouble(), 1.0};
        NSGradient* gradient = [[NSGradient alloc] initWithColors:@[
            nativeColor(colorRole("backgroundStart")), nativeColor(colorRole("backgroundMiddle")), nativeColor(colorRole("backgroundEnd"))]
            atLocations:stops colorSpace:[NSColorSpace sRGBColorSpace]];
        [gradient drawInRect:NSMakeRect(0, 0, width, 2) angle:0];
        const CGFloat sidebar = qBound(0.0, window->property("chromeSidebarWidth").toDouble(), double(width));
        if (sidebar > 0) {
            [nativeColor(colorRole("sidebar")) setFill];
            NSRectFillUsingOperation(NSMakeRect(0, 0, sidebar, 2), NSCompositingOperationSourceOver);
            [nativeColor(colorRole("separator")) setFill];
            NSRectFillUsingOperation(NSMakeRect(sidebar, 0, 1, 2), NSCompositingOperationSourceOver);
        }
        [image unlockFocus];
        native.backgroundColor = [NSColor colorWithPatternImage:image];
        [gradient release];
        [image release];
    } else if (auto* quickWindow = qobject_cast<QQuickWindow*>(window)) {
        const auto color = quickWindow->color();
        native.backgroundColor = [NSColor colorWithSRGBRed:color.redF() green:color.greenF() blue:color.blueF() alpha:1.0];
    }
    native.appearance = [NSAppearance appearanceNamed:darkMode ? NSAppearanceNameDarkAqua : NSAppearanceNameAqua];
    NSApp.appearance = native.appearance;
    if (QCoreApplication::arguments().contains(QStringLiteral("--window-frame-smoke"))) {
        NSButton* minimizeButton = [native standardWindowButton:NSWindowMiniaturizeButton];
        const bool valid = native.titleVisibility == NSWindowTitleVisible &&
            native.titlebarSeparatorStyle == NSTitlebarSeparatorStyleNone &&
            !(native.styleMask & NSWindowStyleMaskFullSizeContentView) &&
            native.movable && !native.movableByWindowBackground &&
            (!theme || native.backgroundColor.type == NSColorTypePattern) &&
            [native standardWindowButton:NSWindowCloseButton] &&
            (native.styleMask & NSWindowStyleMaskMiniaturizable) &&
            minimizeButton && minimizeButton.enabled &&
            !(window->flags() & Qt::FramelessWindowHint) &&
            [native standardWindowButton:NSWindowZoomButton];
        qInfo() << "Native titlebar / visible title, separator, enabled system controls, minimization, standard drag region:"
                << (valid ? "PASS" : "FAIL");
        if (!valid) qFatal("Native window frame regression");
    }
}
