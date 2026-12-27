#import <Foundation/Foundation.h>
static int value;
@interface Callback : NSObject
@end
@implementation Callback
- (void)accept:(void (^)(BOOL))done { done(YES); }
- (void)run:(void (^)(BOOL))done {
    [self accept:^(BOOL flag) { done(flag); }];
}
@end
int main(void) {
    id c = [Callback new];
    int n = 42;
    [c run:^(BOOL flag) { if (flag) value = n; }];
    [c release];
    return value != 42;
}
