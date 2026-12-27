#import <Foundation/Foundation.h>
static int drops;
@interface Token : NSObject
@end
@implementation Token
- (void)dealloc { drops++; }
@end
int main(void) {
    @autoreleasepool {
        {
            Token *t = [Token new];
            Token *other = t;
            t = nil;
            if (drops || !other) return 1;
        }
        if (drops != 1) return 2;
        __weak Token *observer;
        {
            Token *__strong owner = [Token new];
            observer = owner;
            @autoreleasepool {
                id __weak second = observer;
                id strong = second;
                __unsafe_unretained id unowned = strong;
                __autoreleasing id borrowed = strong;
                if (unowned != owner || borrowed != owner || second != owner) return 3;
                second = nil;
                if (second) return 4;
            }
            owner = nil;
        }
        if (observer || drops != 2) return 5;
        NSRect rect;
        NSRect *pointer = &rect;
        if (pointer != &rect) return 6;
    }
    return 0;
}
