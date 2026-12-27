#import <Foundation/Foundation.h>
@interface Count : NSObject { int _value; double scale; }
@end
@implementation Count
- (void)set:(int)n { _value = n; scale = 2.5; }
- (double)result { return _value * scale; }
@end
int main(void) {
    Count *a = [Count new];
    Count *b = [Count new];
    [a set:4];
    [b set:2];
    int ok = [a result] == 10 && [b result] == 5;
    [a release]; [b release];
    return !ok;
}
