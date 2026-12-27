#import <Foundation/Foundation.h>
@interface Base : NSObject
@end
@implementation Base
- (int)value { return 40; }
+ (int)base { return 7; }
@end
@interface Sub : Base
@end
@implementation Sub
- (int)value { return [super value] + 2; }
- (int)check { return [self value] == 42 && _cmd == @selector(check); }
+ (int)answer { return [super base] + 1; }
@end
int main(void) {
    id o = [Sub new];
    int ok = [o check] && [Sub base] == 7 && [Sub answer] == 8;
    [o release];
    return !ok;
}
