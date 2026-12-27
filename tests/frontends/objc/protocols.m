#import <Foundation/Foundation.h>
@protocol Score <NSObject>
@required
- (int)points;
@optional
- (void)reset;
@end
@interface Player : NSObject <Score>
@end
@implementation Player
- (int)points { return 12; }
@end
int main(void) {
    id<Score> p = [Player new];
    int ok = [p conformsToProtocol:@protocol(Score)] && [p points] == 12;
    [p release];
    return !ok;
}
