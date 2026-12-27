#import <Foundation/Foundation.h>
@interface MyPoint : NSObject
@end
@implementation MyPoint
- (double)sum:(NSPoint)p { return p.x + p.y; }
@end
int main(void) {
    @autoreleasepool {
        NSArray<NSString *> *names = @[@"a"];
        NSPoint point = {1.5, 2.5};
        id obj = [MyPoint new];
        int ok = [obj sum:point] == 4 && NSArray.class && names.count == 1;
        [obj release];
        return !ok;
    }
}
