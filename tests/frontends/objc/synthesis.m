#import <Foundation/Foundation.h>
@interface Gauge : NSObject { int raw; }
@property(nonatomic) int level;
@property(nonatomic) int countValue;
@property(nonatomic, readonly) int derived;
@end
@implementation Gauge
@synthesize level = raw;
@synthesize countValue;
@dynamic derived;
- (int)derived { return raw + countValue; }
@end
int main(void) {
    Gauge *g = [Gauge new];
    g.level = 21;
    g.countValue = 7;
    int ok = g.derived == 28;
    [g release];
    return !ok;
}
