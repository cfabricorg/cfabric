#import <Foundation/Foundation.h>
@interface Flags : NSObject
@property(nonatomic, assign) NSUInteger mask;
@end
@implementation Flags
@end
int main(void) {
    Flags *f = [Flags new];
    f.mask = 1;
    f.mask |= 4;
    f.mask += 2;
    int ok = f.mask == 7;
    [f release];
    return !ok;
}
