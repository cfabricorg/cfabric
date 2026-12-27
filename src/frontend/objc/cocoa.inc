/* Minimal LP64 AppKit/WebKit declarations. Only runtime names and public
 * scalar constants are needed to compile without an installed Apple SDK. */
static bool objc_framework_header(CfStr name) {
    bool web = cf_str_eq(name, CF_STR_LIT("WebKit/WebKit.h"));
    if (!web && !cf_str_eq(name, CF_STR_LIT("AppKit/AppKit.h")) &&
        !cf_str_eq(name, CF_STR_LIT("Cocoa/Cocoa.h"))) return false;
    if (!g_cf.objc_appkit) {
        g_cf.objc_appkit = true;
        DEFINE_MACRO("NSApp", "([NSApplication sharedApplication])");
        cf_pp_emit_str(
            "typedef double NSTimeInterval; typedef long NSModalResponse; extern int getpid(void);"
            "enum { NSWindowStyleMaskTitled=1, NSWindowStyleMaskClosable=2, NSWindowStyleMaskMiniaturizable=4,"
            " NSWindowStyleMaskResizable=8, NSWindowStyleMaskFullSizeContentView=32768, NSWindowTitleHidden=1,"
            " NSBackingStoreBuffered=2, NSViewWidthSizable=2, NSViewHeightSizable=16, NSAlertSecondButtonReturn=1001,"
            " NSApplicationActivationPolicyRegular=0, NSEventTypeLeftMouseDown=1, NSEventTypeRightMouseDown=3,"
            " NSEventTypeRightMouseUp=4, NSEventModifierFlagControl=262144 };"
            "static NSRect NSMakeRect(double x,double y,double w,double h){NSRect r={{x,y},{w,h}};return r;}"
            "static double NSWidth(NSRect r){return r.size.width;}"
            "static double NSMinY(NSRect r){return r.origin.y;}"
            "static BOOL NSPointInRect(NSPoint p, NSRect r){return p.x>=r.origin.x && p.y>=r.origin.y &&"
            " p.x<r.origin.x+r.size.width && p.y<r.origin.y+r.size.height;}"
            "@interface NSApplication : NSObject + (id)sharedApplication; - (void)run;"
            "- (BOOL)setActivationPolicy:(NSInteger)p; - (void)activateIgnoringOtherApps:(BOOL)b;"
            "- (void)terminate:(id)sender; - (id)currentEvent; - (void)setMainMenu:(id)m; @end "
            "@interface NSView : NSObject - (id)initWithFrame:(NSRect)f; - (id)superview;"
            "- (NSPoint)convertPoint:(NSPoint)p fromView:(id)v; - (NSRect)convertRect:(NSRect)r fromView:(id)v;"
            "- (NSRect)bounds; - (void)addSubview:(id)v; - (void)setAutoresizingMask:(NSUInteger)m; @end "
            "@interface NSWindow : NSObject - (id)initWithContentRect:(NSRect)r styleMask:(NSUInteger)m backing:(NSUInteger)b defer:(BOOL)d;"
            "- (id)attachedSheet; - (NSRect)contentLayoutRect; - (void)setTitle:(id)t;"
            "- (void)setTitleVisibility:(NSInteger)v; - (void)setTitlebarAppearsTransparent:(BOOL)b;"
            "- (NSUInteger)styleMask; - (void)setStyleMask:(NSUInteger)m; - (void)setBackgroundColor:(id)c;"
            "- (void)setDelegate:(id)d; - (void)center; - (id)contentView; - (void)setContentView:(id)v;"
            "- (void)zoom:(id)s; - (void)performWindowDragWithEvent:(id)e; - (void)makeKeyAndOrderFront:(id)s; @end "
            "@interface NSColor : NSObject + (id)colorWithSRGBRed:(double)r green:(double)g blue:(double)b alpha:(double)a; @end "
            "@interface NSEvent : NSObject - (NSUInteger)type; - (NSUInteger)modifierFlags; - (NSInteger)clickCount; @end "
            "@interface NSMenu : NSObject - (id)initWithTitle:(id)t; - (id)addItemWithTitle:(id)t action:(SEL)a keyEquivalent:(id)k; @end "
            "@interface NSMenuItem : NSObject - (void)setSubmenu:(id)m; - (void)setTarget:(id)t; - (NSInteger)tag;"
            "- (void)setTag:(NSInteger)n; - (void)setHidden:(BOOL)b; - (void)setAllowsKeyEquivalentWhenHidden:(BOOL)b; @end "
            "@interface NSAlert : NSObject - (void)setMessageText:(id)t; - (id)addButtonWithTitle:(id)t;"
            "- (void)beginSheetModalForWindow:(id)w completionHandler:(id)b; @end "
            "@interface NSTextField : NSView - (void)setStringValue:(id)s; - (void)setEditable:(BOOL)b;"
            "- (void)setBezeled:(BOOL)b; - (void)setDrawsBackground:(BOOL)b; - (void)setSelectable:(BOOL)b; @end "
            "@interface NSNotification : NSObject @end "
            "@interface NSBundle : NSObject + (id)mainBundle; - (id)resourcePath; @end "
            "@interface NSPipe : NSObject + (id)pipe; - (id)fileHandleForReading; @end "
            "@interface NSFileHandle : NSObject - (id)availableData; @end "
            "@interface NSDate : NSObject + (id)dateWithTimeIntervalSinceNow:(double)t; - (double)timeIntervalSinceNow; @end "
            "@interface NSData : NSObject @end @interface NSMutableData : NSData + (id)data; - (void)appendData:(id)d; @end "
            "@interface NSThread : NSObject + (void)sleepForTimeInterval:(double)t; @end "
            "@interface NSMutableString : NSString + (id)string; - (void)setString:(id)s; @end "
            "@interface NSFileManager : NSObject + (id)defaultManager; - (BOOL)fileExistsAtPath:(id)p; @end "
            "@interface NSProcessInfo : NSObject + (id)processInfo; - (id)environment; @end "
            "@interface NSURL : NSObject + (id)URLWithString:(id)s; + (id)fileURLWithPath:(id)p; - (id)port; @end "
            "@interface NSURLRequest : NSObject + (id)requestWithURL:(id)u; @end "
            "@interface NSError : NSObject - (id)localizedDescription; @end "
            "@interface NSTask : NSObject - (void)setExecutableURL:(id)u; - (void)setArguments:(id)a;"
            "- (void)setCurrentDirectoryURL:(id)u; - (void)setStandardOutput:(id)o; - (void)setStandardError:(id)e;"
            "- (void)setEnvironment:(id)e; - (BOOL)launchAndReturnError:(id)e; - (void)terminate; @end "
            "@interface __cf_foundation_methods - (id)stringByAppendingPathComponent:(id)c;"
            "- (id)componentsSeparatedByString:(id)s; - (BOOL)hasPrefix:(id)p; - (NSRange)rangeOfString:(id)s;"
            "- (BOOL)isEqual:(id)o; - (BOOL)isKindOfClass:(Class)c; - (id)firstObject; - (id)mutableCopy;"
            "- (id)initWithData:(id)d encoding:(NSUInteger)e; - (int)intValue; @end ");
        DEFINE_MACRO("NSNotFound", "9223372036854775807L");
    }
    if (web && !g_cf.objc_webkit) {
        g_cf.objc_webkit = true;
        cf_pp_emit_str(
            /* Some SDK protocols have no runtime object until an adopting
             * image supplies one. Register the declaration before adoption. */
            "@protocol WKScriptMessageHandler <NSObject> "
            "- (void)userContentController:(id)controller didReceiveScriptMessage:(id)message; @end "
            "@interface WKFrameInfo : NSObject - (BOOL)mainFrame; @end "
            "@interface WKScriptMessage : NSObject - (id)frameInfo; - (id)body; @end "
            "@interface WKUserContentController : NSObject - (void)addScriptMessageHandler:(id)h name:(id)n; @end "
            "@interface WKWebViewConfiguration : NSObject - (id)userContentController; @end "
            "@interface WKWebView : NSView - (id)initWithFrame:(NSRect)f configuration:(id)c;"
            "- (void)setUIDelegate:(id)d; - (void)setAllowsMagnification:(BOOL)b;"
            "- (void)setAllowsLinkPreview:(BOOL)b; - (void)setAllowsBackForwardNavigationGestures:(BOOL)b;"
            "- (void)setUnderPageBackgroundColor:(id)c; - (id)loadRequest:(id)r;"
            "- (void)evaluateJavaScript:(id)s completionHandler:(id)b; @end ");
    }
    return true;
}
