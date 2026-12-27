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
    }
    return 0;
}
