#import <Cocoa/Cocoa.h>
#import <WebKit/WebKit.h>
int main(void) {
    @autoreleasepool {
        NSRect r = NSMakeRect(1,2,3,4);
        return ![NSWindow class] || ![WKWebView class] || NSWidth(r) != 3;
    }
}
