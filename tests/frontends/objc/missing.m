#import <Foundation/Foundation.h>
@protocol MissingProtocol;
@interface Broken : NSObject <MissingProtocol>
@end
@implementation Broken
@end
int main(void) { return 0; }
