#import <Foundation/Foundation.h>
#if !__has_feature(objc_arc) || !__has_feature(objc_arc_weak)
#error ARC feature macros missing
#endif
static int drops;
@interface Token : NSObject
@end
@implementation Token
- (void)dealloc { drops++; }
@end
@interface Holder : NSObject {
    Token *kept;
    __weak Token *seen;
}
@property(nonatomic) Token *child;
- (void)save:(Token *)value;
- (int)valid;
@end
@implementation Holder
- (void)save:(Token *)value { kept = value; seen = kept; }
- (int)valid { return kept && seen == kept; }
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
        Holder *holder = [Holder new];
        {
            Token *first = [Token new];
            Token *second = [Token new];
            [holder save:first];
            holder.child = second;
        }
        @autoreleasepool {
            if (drops != 2 || ![holder valid] || !holder.child) return 7;
        }
        holder = nil;
        if (drops != 4) return 8;
        NSRect rect;
        NSRect *pointer = &rect;
        if (pointer != &rect) return 6;
    }
    return 0;
}
