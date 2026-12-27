#import <Cocoa/Cocoa.h>
#import <WebKit/WebKit.h>
extern void **class_copyProtocolList(Class cls, unsigned int *n);
extern void free(void *);
@interface NativeView : NSView <WKScriptMessageHandler>
@end
@implementation NativeView
- (void)userContentController:(id)u didReceiveScriptMessage:(id)m {}
@end
int main(void) {
    id expected = @protocol(WKScriptMessageHandler);
    if (!expected) return 1;
    unsigned n = 0;
    void **p = class_copyProtocolList([NativeView class], &n);
    int ok = n == 1 && p && p[0] == expected;
    free(p);
    return !ok;
}
