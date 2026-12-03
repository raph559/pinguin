#import <UIKit/UIKit.h>

typedef NS_OPTIONS(NSUInteger, PerformanceHUDMetrics) {
    PerformanceHUDFPS = 1 << 0,
    PerformanceHUDFrameInterval = 1 << 1,
    PerformanceHUDMemory = 1 << 2,
    PerformanceHUDMemoryGraph = 1 << 3,
    PerformanceHUDFrameGraph = 1 << 4,
    PerformanceHUDGPU = 1 << 5,
    PerformanceHUDThermal = 1 << 6,
    PerformanceHUDMemoryHeadroom = 1 << 7,
};

typedef struct {
    uint64_t frames;
    unsigned intervals;
    double intervalSeconds;
    double longestSeconds;
} PerformanceFrameSample;

@protocol PerformanceHUDSource <NSObject>
- (void)setHUDFrameTracking:(BOOL)enabled;
- (PerformanceFrameSample)takeHUDFrameSample;
- (uint64_t)hudGPUBusyNanoseconds;
@end

@interface PerformanceHUD : UIView
- (instancetype)initWithSource:(id<PerformanceHUDSource>)source;
- (void)showMetrics:(PerformanceHUDMetrics)metrics;
@end
