#import <Foundation/Foundation.h>
@interface Foo : NSObject
- (int)add:(int)x to:(int)y;
@end
@implementation Foo
+ (int)answer { return 42; }
- (int)add:(int)x to:(int)y { return x+y; }
@end
int main(void) {
    id o = [[Foo alloc] init];
    int ok = [Foo answer] == 42 && [o add:4 to:6] == 10;
    [o release];
    return !ok;
}
